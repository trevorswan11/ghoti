#include "driver/package/graph.hh"

#include <algorithm>
#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/package/manifest.hh"
#include "module/module.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"

namespace ghoti::package {

namespace {

// Builds a graph outward from its root, a feature or a dependency taken up once each
class resolver {
  public:
    resolver(const resolve_options& options, std::ostream& error_stream)
        : options_{options}, error_stream_{error_stream} {}

    [[nodiscard]] auto run(manifest root) -> stdx::result<graph, clap::error> {
        out_.target = options_.target;
        DISCARD(TRY(add(std::move(root))));
        std::vector<std::string> asked{options_.features.begin(), options_.features.end()};
        if (options_.default_features) {
            const auto& defaults{out_.packages.front().declared.default_features};
            asked.insert(asked.end(), defaults.begin(), defaults.end());
        }
        for (const auto& name : asked) { TRY(turn_on(0, name, "the command line")); }

        // One feature can turn on another, in its own package or in one it depends on
        while (!pending_.empty()) {
            const auto [at, name]{std::move(pending_.back())};
            pending_.pop_back();
            TRY(enable(at, name));
        }
        TRY(apply_script_features());
        TRY(check_acyclic());
        for (auto& each : out_.packages) { std::ranges::sort(each.features); }
        return std::move(out_);
    }

  private:
    [[nodiscard]] auto refuse(std::string message) const -> stdx::err<clap::error> {
        return clap::fatal(error_stream_, std::move(message), clap::error::INVALID_MANIFEST);
    }

    [[nodiscard]] auto name_of(usize at) const -> const std::string& {
        return out_.packages[at].declared.name;
    }

    // Turns on what scripts asked for, which may bring in a package another script asked of
    [[nodiscard]] auto apply_script_features() -> stdx::result<void, clap::error> {
        for (bool changed{true}; changed;) {
            changed = false;
            for (const auto& each : options_.script_features) {
                const auto known{std::ranges::find(paths_, each.manifest)};
                if (known == paths_.end()) { continue; }
                const auto at{static_cast<usize>(known - paths_.begin())};
                if (std::ranges::contains(out_.packages[at].features, each.name)) { continue; }
                TRY(turn_on(
                    at, each.name, fmt::format("the build script of package '{}'", name_of(at))));
                while (!pending_.empty()) {
                    const auto [in, name]{std::move(pending_.back())};
                    pending_.pop_back();
                    TRY(enable(in, name));
                }
                changed = true;
            }
        }
        return {};
    }

    // Puts a package in the graph with the dependencies it always has
    [[nodiscard]] auto add(manifest declared) -> stdx::result<usize, clap::error> {
        const auto at{out_.packages.size()};
        paths_.emplace_back(declared.path);
        out_.packages.emplace_back(node{std::move(declared), {}, {}, {}});
        // The node may move as others are added, so its dependencies are copied first
        const auto dependencies{out_.packages[at].declared.dependencies};
        for (const auto& each : dependencies) {
            if (!each.optional) { DISCARD(TRY(bring_in(at, each))); }
        }
        return at;
    }

    // Makes `needed` part of the build for `from`, answering its place unless the target omits it
    [[nodiscard]] auto bring_in(usize from, const dependency& needed)
        -> stdx::result<stdx::option<usize>, clap::error> {
        if (!needed.when.holds(options_.target)) { return stdx::none; }
        const auto imported{std::ranges::find(
            out_.packages[from].imports, needed.name, &std::pair<std::string, usize>::first)};
        if (imported != out_.packages[from].imports.end()) { return imported->second; }

        const auto      manifest_path{needed.folder / file_cache::MANIFEST_NAME};
        std::error_code ec;
        const auto      known{std::ranges::find_if(paths_, [&](const std::filesystem::path& path) {
            return std::filesystem::equivalent(path, manifest_path, ec);
        })};
        usize           at{static_cast<usize>(known - paths_.begin())};
        if (known == paths_.end()) {
            auto loaded{TRY(load(manifest_path, error_stream_))};
            at = TRY(add(std::move(loaded)));
        }
        if (!out_.packages[at].declared.library(options_.target)) {
            return refuse(
                fmt::format("Package '{}' has no library for '{}' to import as '{}'{}",
                            name_of(at),
                            name_of(from),
                            needed.name,
                            out_.packages[at].declared.library() ? " on this target" : ""));
        }
        out_.packages[from].imports.emplace_back(needed.name, at);

        if (needed.default_features) {
            const auto defaults{out_.packages[at].declared.default_features};
            for (const auto& name : defaults) {
                TRY(turn_on(at, name, fmt::format("package '{}'", name_of(at))));
            }
        }
        for (const auto& name : needed.features) {
            TRY(turn_on(at, name, fmt::format("package '{}'", name_of(from))));
        }
        return at;
    }

    // Queues a feature of the package at `at` that `asker` wants on
    [[nodiscard]] auto turn_on(usize at, const std::string& name, std::string_view asker)
        -> stdx::result<void, clap::error> {
        const auto& package{out_.packages[at]};
        if (std::ranges::contains(package.features, name)) { return {}; }
        if (package.declared.find_feature(name)) {
            pending_.emplace_back(at, name);
            return {};
        }

        std::vector<std::string_view> names;
        names.reserve(package.declared.features.size());
        for (const auto& each : package.declared.features) { names.emplace_back(each.name); }
        if (names.empty()) {
            return refuse(fmt::format("Package '{}' declares no features, so there is no '{}' "
                                      "for {} to turn on",
                                      name_of(at),
                                      name,
                                      asker));
        }
        return refuse(fmt::format("Package '{}' has no feature named '{}', which {} turns on; "
                                  "it has {}",
                                  name_of(at),
                                  name,
                                  asker,
                                  fmt::join(names, ", ")));
    }

    // Turns a queued feature on, with everything it enables
    [[nodiscard]] auto enable(usize at, const std::string& name)
        -> stdx::result<void, clap::error> {
        if (std::ranges::contains(out_.packages[at].features, name)) { return {}; }
        out_.packages[at].features.emplace_back(name);

        const auto enables{out_.packages[at].declared.find_feature(name)->enables};
        const auto asker{fmt::format("feature '{}' of package '{}'", name, name_of(at))};
        for (const std::string& written : enables) {
            const std::string_view entry{written};
            const auto             slash{entry.find('/')};
            if (!entry.starts_with("dep:") && slash == std::string_view::npos) {
                TRY(turn_on(at, written, asker));
                continue;
            }
            const auto named{entry.starts_with("dep:") ? entry.substr(4) : entry.substr(0, slash)};
            const auto needed{*out_.packages[at].declared.find_dependency(named)};
            const auto reached{TRY(bring_in(at, needed))};
            if (reached && slash != std::string_view::npos && !entry.starts_with("dep:")) {
                TRY(turn_on(*reached, std::string{entry.substr(slash + 1)}, asker));
            }
        }
        return {};
    }

    // Packages import each other's code, so one can't reach itself through what it depends on
    [[nodiscard]] auto check_acyclic() const -> stdx::result<void, clap::error> {
        enum class state : u8 {
            UNSEEN,
            OPEN,
            DONE,
        };
        std::vector<state> states(out_.packages.size(), state::UNSEEN);
        std::vector<usize> trail;

        // Each frame is a package and how many of its imports have been followed
        std::vector<std::pair<usize, usize>> stack{{0, 0}};
        states[0] = state::OPEN;
        trail.emplace_back(0);
        while (!stack.empty()) {
            auto& [at, next]{stack.back()};
            if (next == out_.packages[at].imports.size()) {
                states[at] = state::DONE;
                trail.pop_back();
                stack.pop_back();
                continue;
            }
            const auto to{out_.packages[at].imports[next++].second};
            if (states[to] == state::OPEN) {
                std::vector<std::string_view> names;
                names.reserve(trail.size());
                for (const auto each : trail) { names.emplace_back(name_of(each)); }
                names.emplace_back(name_of(to));
                return refuse(fmt::format("Packages depend on each other in a circle: {}",
                                          fmt::join(names, " -> ")));
            }
            if (states[to] == state::UNSEEN) {
                states[to] = state::OPEN;
                trail.emplace_back(to);
                stack.emplace_back(to, 0);
            }
        }
        return {};
    }

  private:
    const resolve_options& options_;
    std::ostream&          error_stream_;
    graph                  out_;
    // Each package's manifest, in the graph's order
    std::vector<std::filesystem::path> paths_;
    // Features waiting to be turned on, each with the package it is in
    std::vector<std::pair<usize, std::string>> pending_;
};

} // namespace

namespace {

// Why no artifact of `package` is the one `import package;` means for `target`
[[nodiscard]] auto no_root_of(const manifest& package, const target::target_facts& target)
    -> std::string {
    std::vector<std::string_view> programs;
    for (const auto& each : package.artifacts) {
        if (each.kind == artifact_kind::EXE && each.when.holds(target)) {
            programs.emplace_back(each.name);
        }
    }
    if (programs.empty()) {
        return fmt::format("Package '{}' builds no library and no executable for this target, so "
                           "it has no root to import",
                           package.name);
    }
    return fmt::format("Package '{}' builds {} executables and no library, so it has no single "
                       "root to import: {}. Give it a library to share code through",
                       package.name,
                       programs.size(),
                       fmt::join(programs, ", "));
}

} // namespace

auto graph::scopes() const -> std::vector<mod::package_scope> {
    std::vector<mod::package_scope> out;
    for (const auto& each : packages) {
        mod::package_scope scope{each.declared.name, each.declared.root, {}, each.features, {}};
        for (const auto& declared : each.declared.features) {
            scope.declared_features.emplace_back(declared.name);
        }
        for (const auto& built : each.declared.artifacts) {
            scope.root_files.emplace_back(built.root);
        }
        if (const auto main{each.declared.main_artifact(target)}) {
            scope.root_file.emplace(main->root);
        } else {
            scope.no_root_file = no_root_of(each.declared, target);
        }
        scope.read_before.emplace_back(each.declared.path);
        if (each.declared.build_script) {
            scope.read_before.emplace_back(each.declared.build_script->root);
        }
        if (!each.scripted.generated.empty()) { scope.folders.emplace_back(each.scripted.out_dir); }
        for (const auto& [name, at] : each.imports) {
            scope.imports.emplace_back(name, packages[at].declared.library(target)->root);
        }
        // What its script generated is imported like a dependency, by the file's name
        for (const auto& file : each.scripted.generated) {
            scope.imports.emplace_back(file.stem().string(), file);
            // One written where no package is belongs with the package it was written for
            std::error_code ec;
            const auto      real{std::filesystem::weakly_canonical(file, ec)};
            const bool      elsewhere{std::ranges::none_of(packages, [&](const node& other) {
                return path_utils::is_within(
                    real, std::filesystem::weakly_canonical(other.declared.root, ec));
            })};
            if (elsewhere) { scope.folders.emplace_back(real.parent_path()); }
        }
        out.emplace_back(std::move(scope));
    }
    return out;
}

auto resolve(manifest root, const resolve_options& options, std::ostream& error_stream)
    -> stdx::result<graph, clap::error> {
    return resolver{options, error_stream}.run(std::move(root));
}

} // namespace ghoti::package
