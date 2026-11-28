#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/sema.hh"

namespace ghoti::tests::helpers {

// The build a program is analyzed for
struct pipeline_settings {
    codegen::target_options target_opts{};
    bool                    runtime_safety{true};
    bool                    testing{false};
    sema::optimize_mode     build_mode{sema::optimize_mode::DEBUG};
    // The program's entry code is attached, for an executable or, with `testing`, its tests
    bool                     entry{false};
    sema::deprecation_policy deprecated_policy{sema::deprecation_policy::WARN};
    // Records names and types into the modules' LSP tables, as the language server asks
    bool index{false};
    // Every declaration is analyzed, not only what the program's roots reach
    bool check_all{true};
};

using library_list = gsl::span<const std::pair<std::string, std::filesystem::path>>;

// UIR Sema's outcome for one program, with everything it points into kept alive
struct uir_sema_run {
    stdx::box<mod::memory_loader>             loader;
    stdx::box<mod::module_manager>            modules;
    stdx::box<sema::context>                  ctx;
    stdx::box<codegen::backend>               backend;
    std::vector<sema::astgen::lowered_module> lowered;
    stdx::option<sema::outcome>               out;
};

// Lowers and analyzes `source`
[[nodiscard]] auto run_uir_sema(std::string_view source, const pipeline_settings& settings = {})
    -> stdx::box<uir_sema_run>;
// Lowers and analyzes the program rooted at `root`, with its entry code when `settings.entry`
// asks for it. `loader` must outlive the run
[[nodiscard]] auto run_uir_sema_files(mod::source_loader&          loader,
                                      const std::filesystem::path& root,
                                      const pipeline_settings&     settings = {},
                                      library_list libraries = {}) -> stdx::box<uir_sema_run>;

// Whether UIR Sema built a program, and what stopped it when it didn't
struct uir_check {
    bool        built{false};
    std::string detail{};
};

// Builds the program rooted at `root` into GIR, which the debug build's verifier also checks
[[nodiscard]] auto check_program(mod::source_loader&          loader,
                                 const std::filesystem::path& root,
                                 const pipeline_settings&     settings  = {},
                                 library_list                 libraries = {}) -> uir_check;
// `check_program` of a single `main.gh`
[[nodiscard]] auto check_source(std::string_view source, const pipeline_settings& settings = {})
    -> uir_check;

// What a program's analysis reports: AstGen's errors, or else Sema's errors and warnings
struct program_diagnostics {
    sema::diagnostics errors;
    sema::diagnostics warnings;
    // What the diagnostics' origins point into, kept alive with them
    stdx::option<stdx::box<mod::memory_loader>>  loader{};
    stdx::option<stdx::box<mod::module_manager>> modules{};
};

// The diagnostics of the program rooted at `root_path`, failing the test if Sema stops instead
[[nodiscard]] auto uir_diagnostics(mod::source_loader&          loader,
                                   const std::filesystem::path& root_path,
                                   const pipeline_settings&     settings,
                                   library_list libraries = {}) -> program_diagnostics;
// The diagnostics of the program rooted at `root_path` in modules `manager` already loads
[[nodiscard]] auto uir_diagnostics(mod::module_manager&         manager,
                                   const std::filesystem::path& root_path,
                                   const pipeline_settings&     settings) -> program_diagnostics;
// The GIR dump, with instruction flags, of a program UIR Sema must accept
[[nodiscard]] auto uir_gir(std::string_view source) -> std::string;

} // namespace ghoti::tests::helpers
