#include "driver/cmd/lsp/analysis_config.hh"

#include <algorithm>

#include <stdx/memory.hh>

#include "codegen/c_library.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "driver/cmd/build/options.hh"
#include "target/options.hh"

namespace ghoti::lsp {

auto analysis_config::target_options() const -> target::target_options {
    return {.triple_str = target, .cpu = cpu, .level = cmd::build::mode_opt_level(mode)};
}

auto analysis_config::links_c_library() const -> bool {
    const auto chosen{codegen::choose_c_library(
        target_options(), {.runtime = c_runtime.value_or(codegen::c_runtime::DETECT)})};
    return chosen && chosen->linked;
}

auto analysis_config::operator==(const analysis_config& other) const -> bool {
    const auto same_modules{
        std::ranges::equal(modules, other.modules, [](const auto& a, const auto& b) {
            return a.name == b.name && a.path == b.path;
        })};
    return target == other.target && cpu == other.cpu && mode == other.mode && same_modules &&
           std_path == other.std_path && warnings == other.warnings &&
           c_headers == other.c_headers && cache_dir == other.cache_dir &&
           comptime_step_limit == other.comptime_step_limit &&
           comptime_heap_limit == other.comptime_heap_limit &&
           comptime_seed == other.comptime_seed && c_runtime == other.c_runtime &&
           library_tests == other.library_tests && packages == other.packages;
}

auto default_analysis_config() -> const stdx::rc<const analysis_config>& {
    static const auto config{stdx::make_rc<const analysis_config>()};
    return config;
}

} // namespace ghoti::lsp
