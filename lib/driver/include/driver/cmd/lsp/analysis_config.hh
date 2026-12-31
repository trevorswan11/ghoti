#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/c_headers.hh"
#include "module/module.hh"
#include "sema/context.hh"
#include "sema/warnings.hh"
#include "target/options.hh"

namespace ghoti::lsp {

// What an analysis is configured with, which a base or kept analysis must share to be reused
struct analysis_config {
    stdx::option<std::string>               target{};
    std::string                             cpu{"generic"};
    sema::optimize_mode                     mode{sema::optimize_mode::DEBUG};
    std::vector<cmd::build::module_binding> modules{};
    stdx::option<std::filesystem::path>     std_path{};
    sema::warning_levels                    warnings{};
    // How the C headers a file imports are read, and the folder their translations are kept in
    cmd::c_header_options               c_headers{};
    stdx::option<std::filesystem::path> cache_dir{};
    // How many compile-time instructions one analysis may run, unbounded when none
    stdx::option<u64> comptime_step_limit{50'000'000};
    // How many bytes compile-time allocations not yet freed may hold, unbounded when none
    stdx::option<u64> comptime_heap_limit{u64{256} << 20U};
    // What `@comptimeSeed()` gives, the setting's or else the workspace manifest's
    stdx::option<u64> comptime_seed{};
    // Which C runtime a build would link, the setting's or else the workspace manifest's
    stdx::option<codegen::c_runtime> c_runtime{};
    // Whether the workspace holds std itself, whose own tests are then worth analyzing
    bool library_tests{false};
    // The workspace's package and each one it reaches, with its own imports and features
    std::vector<mod::package_scope> packages{};

    [[nodiscard]] auto target_options() const -> target::target_options;
    // What `@cfg (link_libc)` reports, with no link inputs to look at
    [[nodiscard]] auto links_c_library() const -> bool;
    [[nodiscard]] auto operator==(const analysis_config& other) const -> bool;
};

// The configuration analyses use when nothing says otherwise
[[nodiscard]] auto default_analysis_config() -> const stdx::rc<const analysis_config>&;

} // namespace ghoti::lsp
