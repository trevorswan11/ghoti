#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "codegen/backend.hh"
#include "codegen/target.hh"
#include "module/memory_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/source_loader.hh"
#include "sema/astgen/astgen.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "sema/warnings.hh"
#include "target/options.hh"

namespace ghoti::tests::helpers {

// The build a program is analyzed for
struct analysis_settings {
    target::target_options target_opts{};
    bool                   runtime_safety{true};
    bool                   testing{false};
    // What `@cfg (link_libc)` reports, which the entry code is chosen by
    bool                link_libc{false};
    sema::optimize_mode build_mode{sema::optimize_mode::DEBUG};
    // The program's entry code is attached, for an executable or, with `testing`, its tests
    bool                entry{false};
    sema::warning_level deprecated_policy{sema::warning_level::WARN};
    // Snippets leave names unused freely, so only the tests about them report them
    sema::warning_level unused_policy{sema::warning_level::ALLOW};
    sema::warning_level unused_mut_policy{sema::warning_level::ALLOW};
    // How many compile-time instructions the analysis may run, unbounded when none
    stdx::option<u64> eval_step_limit{};
    // What `@comptimeSeed()` gives
    u64 comptime_seed{sema::DEFAULT_COMPTIME_SEED};
    // `--randomize-layout`'s seed
    stdx::option<u64> layout_seed{};
    // Records names and types into the modules' LSP tables, as the language server asks
    bool index{false};
    // Every declaration is analyzed, not only what the program's roots reach
    bool check_all{true};
    // A test build analyzes the tests of every module it checks in full, as the editor does
    bool test_all{false};
    // Modules an earlier analysis checked, analyzed only where something reaches them
    std::vector<std::filesystem::path> checked_before{};
    // Stops the analysis at its next declaration once set
    stdx::option<const std::atomic<bool>&> cancel{};
};

using library_list = gsl::span<const std::pair<std::string, std::filesystem::path>>;

// Sema's outcome for one program, with everything it points into kept alive
struct analyzed_program {
    stdx::box<mod::memory_loader>             loader;
    stdx::box<mod::module_manager>            modules;
    stdx::box<sema::context>                  ctx;
    stdx::box<codegen::backend>               backend;
    std::vector<sema::astgen::lowered_module> lowered;
    stdx::option<sema::outcome>               out;
};

// Lowers and analyzes `source`
[[nodiscard]] auto analyze_source(std::string_view source, const analysis_settings& settings = {})
    -> stdx::box<analyzed_program>;
// Lowers and analyzes the program rooted at `root`, with its entry code when `settings.entry`
// asks for it. `loader` must outlive the run
[[nodiscard]] auto analyze_files(mod::source_loader&          loader,
                                 const std::filesystem::path& root,
                                 const analysis_settings&     settings = {},
                                 library_list libraries = {}) -> stdx::box<analyzed_program>;

// Whether Sema built a program, and what stopped it when it didn't
struct build_check {
    bool        built{false};
    std::string detail{};
};

// Builds the program rooted at `root` into GIR, which the debug build's verifier also checks
[[nodiscard]] auto check_program(mod::source_loader&          loader,
                                 const std::filesystem::path& root,
                                 const analysis_settings&     settings  = {},
                                 library_list                 libraries = {}) -> build_check;
// `check_program` of a single `main.gh`
[[nodiscard]] auto check_source(std::string_view source, const analysis_settings& settings = {})
    -> build_check;

// What a program's analysis reports: AstGen's errors, or else Sema's errors and warnings
struct program_diagnostics {
    sema::diagnostics errors;
    sema::diagnostics warnings;
    // What the diagnostics' origins point into, kept alive with them
    stdx::option<stdx::box<mod::memory_loader>>  loader{};
    stdx::option<stdx::box<mod::module_manager>> modules{};
};

// The diagnostics of the program rooted at `root_path`, failing the test if Sema stops instead
[[nodiscard]] auto diagnostics_of(mod::source_loader&          loader,
                                  const std::filesystem::path& root_path,
                                  const analysis_settings&     settings,
                                  library_list libraries = {}) -> program_diagnostics;
// The diagnostics of the program rooted at `root_path` in modules `manager` already loads
[[nodiscard]] auto diagnostics_of(mod::module_manager&         manager,
                                  const std::filesystem::path& root_path,
                                  const analysis_settings&     settings) -> program_diagnostics;
// The error messages of a program whose root is `source`, built with std available
[[nodiscard]] auto messages_with_std(std::string_view source) -> std::vector<std::string>;
// The error codes of a program whose root is `source`, built with std available
[[nodiscard]] auto codes_with_std(std::string_view source) -> std::vector<sema::error>;
// The GIR dump, with instruction flags, of a program Sema must accept
[[nodiscard]] auto analyzed_gir(std::string_view source) -> std::string;

} // namespace ghoti::tests::helpers
