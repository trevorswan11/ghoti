#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "compiler/sema/context.hh"
#include "driver/cmd/build/options.hh"

namespace ghoti::lsp {

// What an analysis is configured with, which a base or kept analysis must share to be reused
struct analysis_config {
    stdx::option<std::string>               target{};
    std::string                             cpu{"generic"};
    sema::optimize_mode                     mode{sema::optimize_mode::DEBUG};
    std::vector<cmd::build::module_binding> modules{};
    stdx::option<std::filesystem::path>     std_path{};
    sema::deprecation_policy                deprecated{sema::deprecation_policy::WARN};
    sema::deprecation_policy                unused{sema::deprecation_policy::WARN};
    // How many compile-time instructions one analysis may run, unbounded when none
    stdx::option<u64> comptime_step_limit{50'000'000};

    [[nodiscard]] auto target_options() const -> codegen::target_options;
    [[nodiscard]] auto operator==(const analysis_config& other) const -> bool;
};

// The configuration analyses use when nothing says otherwise
[[nodiscard]] auto default_analysis_config() -> const stdx::rc<const analysis_config>&;

} // namespace ghoti::lsp
