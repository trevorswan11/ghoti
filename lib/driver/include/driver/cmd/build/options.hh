#pragma once

#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/backend.hh"
#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/linker.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/c_headers.hh"
#include "gir/module.hh"
#include "module/file_loader.hh"
#include "module/module.hh"
#include "sema/astgen/astgen.hh"
#include "sema/context.hh"
#include "sema/warnings.hh"
#include "support/tempfile.hh"
#include "target/options.hh"

namespace CLI { class App; } // namespace CLI

namespace ghoti::cmd::build {

// Where a build writes what it makes when not told where, relative to the folder it runs in
constexpr std::string_view DEFAULT_OUTPUT_DIR{"ghoti-out"};

struct module_binding {
    std::string           name;
    std::filesystem::path path;
};

// Raw options populated directly by CLI parser
struct raw_options {
    // The one file `run`, `test` and `analyze` start from
    std::string input;
    // A build's positional files: at most one ghoti source, plus objects, archives, assembly or IR
    std::vector<std::string> inputs;
    std::string              output;
    std::string              target;
    std::string              cpu{"generic"};
    std::string              features;
    std::string              mode{"debug"};
    std::vector<std::string> module_raw_args;
    std::vector<std::string> extra_objects;
    // What a package's manifests link, which an artifact that can't hold a library leaves out
    std::vector<std::string> package_inputs;
    std::vector<std::string> assembly_inputs;
    std::vector<std::string> ir_inputs;
    std::vector<std::string> library_paths;
    std::vector<std::string> libraries;
    std::vector<std::string> forwarded_args;
    std::vector<std::string> test_filters;
    // `--feature`: what `@cfg(feature.name)` reports as on
    std::vector<std::string> enabled_features;
    // `--no-default-features`: whether the features a package turns on by default are left off
    bool no_default_features{false};
    // Whether the package a single file is in may have its build scripts run for it
    bool runs_scripts{true};
    // The packages of a package build, which nothing on the command line names
    std::vector<mod::package_scope> packages{};
    // Every feature the package being built declares, which only a package build knows
    stdx::option<std::vector<std::string>> declared_features{};
    bool                                   debug_passes{false};
    bool                                   time_passes{false};
    u32                                    codegen_units{0};
    bool                                   dynamic{false};
    bool                                   no_compiler_rt{false};
    bool                                   strip{false};
    bool                                   lto{false};
    // `--debug-info` and `--no-debug-info`, which otherwise follow the mode
    bool debug_info{false};
    bool no_debug_info{false};
    // `--c-runtime`: which C runtime the link brings, empty when not given
    std::string c_runtime{};
    // `--mingw-dir`: the MinGW lib directory that runtime comes from, empty for the shipped one
    std::string mingw_dir;
    // `--libc-dir`: the folder a Linux link takes its C library from, empty for the machine's own
    std::string libc_dir;
    // `--stack-size` in bytes, zero when not given
    u64                      stack_size{0};
    std::vector<std::string> warnings;
    usize                    error_limit{0};
    // `--comptime-seed`: a number, `random`, or empty for the default
    std::string comptime_seed;
    // `--randomize-layout`: a number, `random` when given bare, or empty when not given
    std::string randomize_layout;

    // `--out-dir`: where an unnamed output and dumps go, `ghoti-out` when empty
    std::string               out_dir;
    stdx::option<std::string> emit_gir_path;
    stdx::option<std::string> emit_llvm_ir_path;
    stdx::option<std::string> emit_llvm_bc_path;
    stdx::option<std::string> emit_asm_path;
    stdx::option<std::string> emit_uir_path;
    stdx::option<std::string> emit_h_path;
    std::string               cache_dir;
    // How the C headers the program imports are read
    c_header_options c_headers;
    bool             check_all{false};
    bool             recover_syntax{false};
};

// A build input that isn't the ghoti source
struct build_input {
    std::filesystem::path path;
    codegen::input_kind   kind;
};

struct options {
    // The ghoti source, empty when the build is of other files alone
    std::filesystem::path       input_path{};
    std::filesystem::path       output_path{};
    target::target_options      target_opts{};
    codegen::optimizer_options  opt_opts{};
    std::vector<module_binding> modules{};
    // Objects and archives to link, and assembly and LLVM IR files compiled to objects first
    std::vector<std::filesystem::path> extra_objects{};
    // Libraries the program is linked with later, which only say whether it uses the C library
    std::vector<std::filesystem::path> later_libraries{};
    // Files `--assembly` and `--llvm-ir` name, compiled as that whatever their extension
    std::vector<std::filesystem::path> assembly_inputs{};
    std::vector<std::filesystem::path> ir_inputs{};
    std::vector<std::filesystem::path> library_paths{};
    std::vector<std::string>           libraries{};
    std::vector<std::string>           forwarded_args{};
    std::vector<std::string>           test_filters{}; // `--filter`: the tests a test build keeps
    // The packages of the build, each of whose modules has its own imports and features
    std::vector<mod::package_scope> packages{};
    // What `@cfg(feature.name)` reports as on, and every feature a package declares
    std::vector<std::string>               enabled_features{};
    stdx::option<std::vector<std::string>> declared_features{};
    bool                                   dynamic{false};
    bool                                   compiler_rt{true};
    bool                                   strip{false}; // `--strip`: no symbol table is linked in
    // `--lto`: the linker optimizes the build's code together, when it links with optimization
    bool lto{false};
    // Whether the program carries debug info, which a stripped image never does
    bool debug_info{false};
    // False for an image `run` and `test` build to a temporary path and delete afterwards
    bool                                keeps_output{true};
    codegen::c_runtime                  c_runtime{codegen::c_runtime::DETECT};
    stdx::option<std::filesystem::path> mingw_dir{};
    stdx::option<std::filesystem::path> libc_dir{};
    // `--stack-size`: how far an executable's stack may grow, over the 16 MiB default
    stdx::option<u64>    stack_size{};
    sema::optimize_mode  mode{sema::optimize_mode::DEBUG};
    bool                 runtime_safety{true};
    sema::warning_levels warnings{};
    stdx::option<usize>  error_limit{};
    u64                  comptime_seed{sema::DEFAULT_COMPTIME_SEED};
    // `--randomize-layout`: default-layout aggregates are shuffled from this seed
    stdx::option<u64> layout_seed{};
    bool output_explicit{false}; // `ghoti test` only: true when `-o/--output` was given

    stdx::option<std::filesystem::path> emit_gir_path{};
    stdx::option<std::filesystem::path> emit_llvm_ir_path{};
    stdx::option<std::filesystem::path> emit_llvm_bc_path{};
    stdx::option<std::filesystem::path> emit_asm_path{};
    stdx::option<std::filesystem::path> emit_uir_path{};
    // The C header declaring the program's exports
    stdx::option<std::filesystem::path> emit_h_path{};
    // `--cache-dir`: where the build keeps what it derives, over the project's own cache folder
    stdx::option<std::filesystem::path> cache_dir{};
    // How the C headers the program imports are read
    c_header_options c_headers{};
    // Analyzes every declaration, not only what the build's roots reach
    bool check_all{false};
    // Reads past syntax errors as the editor does and analyzes what stands around them
    bool recover_syntax{false};

    // The folder this build keeps what it derives from the project in
    [[nodiscard]] auto local_cache_dir() const -> std::filesystem::path;

    // Every input beside the ghoti source with what it is, in the order it links
    [[nodiscard]] auto other_inputs() const -> std::vector<build_input>;

    static auto process_raw(const raw_options&   raw,
                            codegen::output_type type,
                            std::ostream& error_stream) -> stdx::result<options, clap::error>;

    // Writes the GIR / LLVM IR / assembly dumps requested via
    // --emit-gir / --emit-llvm-ir / --emit-asm, if any.
    [[nodiscard]] auto emit_debug_artifacts(codegen::backend&       backend,
                                            gir::module_t&          gir_mod,
                                            std::ostream&           error_stream,
                                            codegen::build_artifact artifact) const
        -> stdx::result<void, clap::error>;

    // Points `output_path` at a fresh absolute temp executable path tagged with `tag`
    auto use_temp_executable_output(std::string_view tag) -> void;

    auto make_output_path_absolute() -> void;
};

using analyzed_module = std::pair<gsl::not_null<mod::module_t*>, gir::module_t>;

// Owns the loader, module manager, analysis context and backend every compiling subcommand drives
class compilation {
  public:
    compilation(options& opts, std::ostream& error_stream);

    // Validates the input file, registers the stdlib and `-m` modules, and runs sema.
    [[nodiscard]] auto analyze(bool for_test_executable = false)
        -> stdx::result<analyzed_module, clap::error>;

    [[nodiscard]] auto get_ctx() noexcept -> sema::context& { return ctx_; }
    [[nodiscard]] auto get_backend() noexcept -> codegen::backend& { return backend_; }

    // The command line's objects, search paths, and libraries, plus the target's compiler builtins
    [[nodiscard]] auto linker_options() -> codegen::extra_linker_options;

    // What links beside the ghoti object: the other inputs, each compiled first if it needs it
    [[nodiscard]] auto link_inputs()
        -> stdx::result<gsl::span<const std::filesystem::path>, clap::error>;

    // Builds what `type` names from the other inputs alone, when there is no ghoti source
    [[nodiscard]] auto build_without_source(codegen::output_type type)
        -> stdx::result<void, clap::error>;

  private:
    [[nodiscard]] auto run_astgen(bool for_test_executable)
        -> stdx::result<std::vector<sema::astgen::lowered_module>, clap::error>;
    [[nodiscard]] auto run_sema(gsl::span<const sema::astgen::lowered_module> lowered,
                                bool                                          for_test_executable)
        -> stdx::result<analyzed_module, clap::error>;
    [[nodiscard]] auto validate_input_path() -> stdx::result<void, clap::error>;
    [[nodiscard]] auto ensure_output_directory() -> stdx::result<void, clap::error>;
    [[nodiscard]] auto ensure_directory(const std::filesystem::path& parent)
        -> stdx::result<void, clap::error>;
    [[nodiscard]] auto setup_module_manager() -> stdx::result<void, clap::error>;
    // Compiles each assembly, LLVM IR and C input to an object, once
    [[nodiscard]] auto prepare_link_inputs() -> stdx::result<void, clap::error>;
    // Decides from the link's inputs whether it brings a C library, which `@cfg` then reports
    [[nodiscard]] auto settle_c_library() -> stdx::result<void, clap::error>;
    // Decides again with the libraries `extern("lib")` declarations name: whether it changed
    [[nodiscard]] auto
    settle_source_libraries(gsl::span<const sema::astgen::lowered_module> lowered)
        -> stdx::result<bool, clap::error>;
    // The object the C source `source` compiles to, optimized as the rest of the build is
    [[nodiscard]] auto compile_c(const std::filesystem::path& source)
        -> stdx::result<std::filesystem::path, clap::error>;

  private:
    options&            opts_;
    std::ostream&       error_stream_;
    mod::file_loader    loader_;
    mod::module_manager manager_;
    c_header_translator c_headers_;
    sema::context       ctx_;
    codegen::backend    backend_{ctx_};
    // What links beside the ghoti object, and the temporary objects among it
    stdx::option<std::vector<std::filesystem::path>> link_inputs_{};
    std::vector<stdx::box<tempfile>>                 compiled_inputs_{};
    // The inputs that were compiled from C
    std::vector<std::filesystem::path> c_objects_{};
    // What `@cfg (link_libc)` told the program, once its link inputs were known
    stdx::option<bool> link_libc_{};
};

[[nodiscard]] auto report_codegen_error(std::ostream& error_stream, const codegen::diagnostic& diag)
    -> stdx::err<clap::error>;

// Runs a just-built executable and maps its exit status onto the driver's result.
[[nodiscard]] auto run_built_executable(const options& opts,
                                        std::ostream&  error_stream,
                                        bool cleanup_output) -> stdx::result<void, clap::error>;

// `debug`, `release_safe`, `release_fast` or `release_small`
[[nodiscard]] auto parse_optimize_mode(std::string_view name) -> stdx::option<sema::optimize_mode>;
[[nodiscard]] auto mode_opt_level(sema::optimize_mode mode) -> target::opt_level;
[[nodiscard]] auto mode_has_runtime_safety(sema::optimize_mode mode) -> bool;
// What each `-W family=level` sets, in order, or what is wrong with the first that is malformed
[[nodiscard]] auto parse_warning_levels(gsl::span<const std::string> written)
    -> stdx::result<sema::warning_levels, std::string>;
// `name,path`, as `-m` writes a library module
[[nodiscard]] auto parse_module_binding(std::string_view raw) -> stdx::option<module_binding>;

// Helper to register standard build options into CLI subcommands
// `-W family=warn|error|ignore`, shared by every subcommand that runs sema
auto add_policy_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// The seed `--randomize-layout` names, if any, drawing one for `random` and printing it
[[nodiscard]] auto layout_seed_of(std::string_view raw, std::ostream& error_stream)
    -> stdx::result<stdx::option<u64>, clap::error>;
// The seed `--comptime-seed` names, drawing one from the OS for `random` and printing it
[[nodiscard]] auto comptime_seed_of(std::string_view raw, std::ostream& error_stream)
    -> stdx::result<u64, clap::error>;

// `--error-limit N`, shared by every subcommand that prints compile errors
auto add_error_limit_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `-M,--mode debug|release_safe|release_fast|release_small`, shared by every compiling subcommand
auto add_mode_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;

// `--assembly` and `--llvm-ir`, which name an input's kind where its extension doesn't
auto add_input_kind_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--out-dir`, the folder an output or dump goes to when it isn't named
auto add_out_dir_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `name` with an optional `=FILE`, which with none writes `<program><extension>` beside it
auto add_emit_flag(gsl::not_null<CLI::App*>   subcmd,
                   stdx::option<std::string>& path,
                   std::string_view           name,
                   std::string_view           what,
                   std::string_view           extension) -> void;
// `--cpu` and `--features`
auto add_cpu_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--feature`, shared by every subcommand that analyzes
auto add_feature_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--strip`, shared by every subcommand that links
auto add_strip_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--lto`, shared by every subcommand that links
auto add_lto_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--debug-info` and `--no-debug-info`, shared by every subcommand that compiles
auto add_debug_info_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--c-runtime` and `--mingw-dir`, shared by every subcommand that compiles
auto add_c_runtime_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--stack-size`, shared by every subcommand that links an executable
auto add_stack_size_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `--no-compiler-rt`, shared by every subcommand that links
auto add_compiler_rt_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// `-I`, `--isystem`, `-D`, `-U`, `--std` and `--no-system-includes`, for the C headers imported
auto add_c_header_options(gsl::not_null<CLI::App*> subcmd, c_header_options& opts) -> void;
// `--cache-dir`, where the build keeps what it derives from the project
auto add_cache_dir_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// The flags that shape analysis: modules, target, mode, diagnostics, and the GIR / UIR dumps
auto setup_analysis_flags(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void;
// The analysis flags plus output, linking, pass, and LLVM IR / assembly flags
auto setup_flags(gsl::not_null<CLI::App*>       subcmd,
                 raw_options&                   opts,
                 stdx::option<std::string_view> output_desc) -> void;

} // namespace ghoti::cmd::build
