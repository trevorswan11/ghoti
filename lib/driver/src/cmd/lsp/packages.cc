#include "driver/cmd/lsp/packages.hh"

#include <algorithm>
#include <filesystem>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "driver/package/script.hh"
#include "module/stdlib.hh"
#include "support/file_cache.hh"
#include "target/triple.hh"

namespace ghoti::lsp {

namespace {

constexpr char ESCAPE{'\x1b'};

// `text` without the terminal styling a command line's errors carry, or the blanks around it
[[nodiscard]] auto plain(std::string_view text) -> std::string {
    std::string out;
    for (usize i{0}; i < text.size(); ++i) {
        if (text[i] != ESCAPE) {
            out.push_back(text[i]);
            continue;
        }
        while (i < text.size() && text[i] != 'm') { ++i; }
    }
    const auto last{out.find_last_not_of(" \t\r\n")};
    out.erase(last == std::string::npos ? 0 : last + 1);
    return out;
}

auto add_missing(std::vector<std::string>& into, const std::vector<std::string>& from) -> void {
    for (const auto& each : from) {
        if (!std::ranges::contains(into, each)) { into.emplace_back(each); }
    }
}

} // namespace

auto with_packages(analysis_config              config,
                   const std::filesystem::path& root,
                   gsl::span<const std::string> features,
                   bool                         default_features) -> packaged_config {
    PROFILE_FUNCTION();
    const auto found{root.empty() ? stdx::none : package::find_manifest(root)};
    if (!found) { return {.config = std::move(config)}; }

    std::ostringstream said;
    auto               manifest{package::load(*found, said)};
    if (!manifest) { return {.config = std::move(config), .problems = plain(said.str())}; }
    const auto target{target::target_facts::resolve(
        config.target ? stdx::option<std::string_view>{*config.target} : stdx::none)};
    // A script is never run from an editor, which reads what the last build's script answered
    const bool scripted{manifest->build_script.has_value()};
    const auto cache_dir{config.cache_dir ? *config.cache_dir : file_cache::local_dir(root)};
    const auto packages{
        package::resolve_with_scripts(*manifest,
                                      {.features         = features,
                                       .default_features = default_features,
                                       .target           = target,
                                       .script_features  = {}},
                                      {.triple    = config.target.value_or(std::string{}),
                                       .profile   = "debug",
                                       .cache_dir = cache_dir,
                                       .run       = false},
                                      said)};
    if (!packages) { return {.config = std::move(config), .problems = plain(said.str())}; }

    config.packages = packages->scopes();
    if (!config.comptime_seed) { config.comptime_seed = packages->root().declared.comptime_seed; }
    // A header is read as any artifact of the package reads it, and as its dependencies ask
    const auto take{[&](const package::artifact& from) {
        add_missing(config.c_headers.include_dirs, from.include_dirs);
        add_missing(config.c_headers.defines, from.defines);
        // The first artifact to name a C runtime speaks for the workspace
        const auto runtime{codegen::parse_c_runtime(from.c_runtime)};
        const bool named{runtime && *runtime != codegen::c_runtime::DETECT};
        if (!config.c_runtime && named) { config.c_runtime = runtime; }
    }};
    for (const auto& each : packages->root().declared.artifacts) {
        if (each.when.holds(target)) { take(each); }
    }
    for (const auto& each : packages->packages | std::views::drop(1)) {
        take(*each.declared.library(target));
    }
    for (const auto& each : packages->packages) {
        add_missing(config.c_headers.include_dirs, each.scripted.include_dirs);
        add_missing(config.c_headers.defines, each.scripted.defines);
    }
    // The script itself is a file of the workspace, which imports its helper by name
    const auto helper{scripted ? mod::find_lib_path("build/script.gh") : stdx::none};
    const bool bound{std::ranges::contains(
        config.modules, package::SCRIPT_MODULE, &cmd::build::module_binding::name)};
    if (helper && !bound) {
        config.modules.push_back({.name = std::string{package::SCRIPT_MODULE}, .path = *helper});
    }
    return {.config = std::move(config), .problems = plain(said.str())};
}

} // namespace ghoti::lsp
