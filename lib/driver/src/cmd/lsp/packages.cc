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

#include "compiler/codegen/target.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"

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
    const auto target{codegen::target_facts::resolve(
        config.target ? stdx::option<std::string_view>{*config.target} : stdx::none)};
    const auto packages{package::resolve(
        std::move(*manifest),
        {.features = features, .default_features = default_features, .target = target},
        said)};
    if (!packages) { return {.config = std::move(config), .problems = plain(said.str())}; }

    config.packages = packages->scopes();
    // A header is read as any artifact of the package reads it, and as its dependencies ask
    const auto take{[&](const package::artifact& from) {
        add_missing(config.c_headers.include_dirs, from.include_dirs);
        add_missing(config.c_headers.defines, from.defines);
    }};
    for (const auto& each : packages->root().declared.artifacts) {
        if (each.when.holds(target)) { take(each); }
    }
    for (const auto& each : packages->packages | std::views::drop(1)) {
        take(*each.declared.library());
    }
    return {.config = std::move(config), .problems = plain(said.str())};
}

} // namespace ghoti::lsp
