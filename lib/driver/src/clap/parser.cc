#include "driver/clap/parser.hh"

#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/clap/formatter.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/build/run.hh"
#include "driver/cmd/build/test.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/format/formatter.hh"
#include "driver/cmd/format/options.hh"
#include "driver/cmd/info/env.hh"
#include "driver/cmd/info/targets.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/server.hh"
#include "driver/cmd/lsp/settings.hh"
#include "driver/cmd/lsp/supervisor.hh"
#include "driver/cmd/package.hh"
#include "driver/cmd/package_settings.hh"
#include "driver/cmd/repl/shell.hh"
#include "driver/cmd/translate_c.hh"
#include "driver/package/manifest.hh"
#include "ghoti/config.h"
#include "support/env.hh"

namespace ghoti::clap {

namespace {

constexpr auto INPUT_FILES_HELP{
    "Input files: a source file (.gh), and objects (.o / .obj), archives (.a / .lib), shared "
    "libraries (.so / .dylib / .dll), assembly (.s) or LLVM IR (.ll / .bc)"};
constexpr auto OBJECT_HELP{"Link an object file or archive, or an assembly (.s) or LLVM IR "
                           "(.ll / .bc) file compiled first"};

// `run`, `test` and `analyze` start from ghoti source, which other inputs can't stand in for
[[nodiscard]] auto require_source(const cmd::build::options& opts,
                                  std::string_view           command,
                                  std::ostream& error_stream) -> stdx::result<void, error> {
    if (!opts.input_path.empty()) { return {}; }
    return fatal(error_stream,
                 fmt::format("'ghoti {}' needs a ghoti source file", command),
                 error::MISSING_INPUT_FILE);
}

} // namespace

parser::parser(i32 argc, char** argv, std::ostream& error_stream, bool ensure_utf8) noexcept
    : argc_{argc}, error_stream_{error_stream} {
    PROFILE_FUNCTION();
    VERIFY(argc > 0, "The program name must be present");
    app_.formatter(stdx::make_rc<formatter>());
    argv_ = ensure_utf8 ? app_.ensure_utf8(argv) : argv;
}

auto parser::parse() -> stdx::result<stdx::box<cmd::command>, error> {
    PROFILE_FUNCTION();
    app_.set_version_flag("-v,--version",
                          fmt::format("ghoti v{} ({})", GHOTI_VERSION_STR, GHOTI_GIT_INFO));
    app_.require_subcommand(1);

    const auto repl_cmd{setup_repl_subcmd()};
    const auto lsp_cmd{setup_lsp_subcmd()};
    const auto build_obj_cmd{setup_build_obj_subcmd()};
    const auto build_exe_cmd{setup_build_exe_subcmd()};
    const auto build_lib_cmd{setup_build_lib_subcmd()};
    const auto fmt_cmd{setup_fmt_subcmd()};
    const auto test_cmd{setup_test_subcmd()};
    const auto run_cmd{setup_run_subcmd()};
    const auto analyze_cmd{setup_analyze_subcmd()};
    const auto targets_cmd{setup_targets_subcmd()};
    const auto env_cmd{setup_env_subcmd()};
    const auto translate_c_cmd{setup_translate_c_subcmd()};
    const auto build_cmd{setup_build_subcmd()};
    const auto new_cmd{setup_new_subcmd()};
    const auto add_cmd{setup_add_subcmd()};
    // Set after the subcommands, which copy their parent's usage when made and so build their own
    app_.usage("Usage: ghoti [command] [options]");

    // No arguments should be handled by printing help and exiting
    if (argc_ == 1) {
        fmt::println(error_stream_, "{}", app_.help());
        return fatal(error_stream_, "expected command argument", error::MISSING_SUBCOMMAND);
    }

    try {
        app_.parse(argc_, argv_);
    } catch (const CLI::ParseError& e) { return stdx::err{static_cast<error>(app_.exit(e))}; };

    if (repl_cmd->parsed()) { return stdx::make_box<cmd::shell>(error_stream_); }
    if (lsp_cmd->parsed()) {
        const auto& raw{lsp_analysis_opts_};
        if (!raw.target.empty()) {
            if (const auto problem{codegen::unsupported_target(raw.target)}) {
                return fatal(error_stream_,
                             fmt::format("{}; 'ghoti targets' lists what this compiler builds for",
                                         *problem),
                             error::INVALID_TARGET);
            }
        }
        const auto mode{cmd::build::parse_optimize_mode(raw.mode)};
        if (!mode) {
            return fatal(error_stream_,
                         fmt::format("unknown build mode '{}'", raw.mode),
                         error::INVALID_OPTIMIZATION);
        }
        auto warnings{cmd::build::parse_warning_levels(raw.warnings)};
        if (!warnings) { return fatal(error_stream_, warnings.error(), error::INVALID_WARNING); }
        const auto comptime_seed{cmd::build::comptime_seed_of(raw.comptime_seed, error_stream_)};
        if (!comptime_seed) { return stdx::err{comptime_seed.error()}; }
        const bool           seeded{!raw.comptime_seed.empty()};
        lsp::analysis_config config{
            .target    = raw.target.empty() ? stdx::none : stdx::option<std::string>{raw.target},
            .cpu       = raw.cpu.empty() ? "generic" : raw.cpu,
            .mode      = *mode,
            .modules   = {},
            .std_path  = stdx::none,
            .warnings  = *warnings,
            .c_headers = raw.c_headers,
            .cache_dir = stdx::none,
        };
        if (seeded) { config.comptime_seed = *comptime_seed; }
        for (const auto& written : raw.module_raw_args) {
            auto binding{cmd::build::parse_module_binding(written)};
            if (!binding) {
                return fatal(
                    error_stream_,
                    fmt::format("invalid module format '{}', expected '<name>,<path>'", written),
                    error::INVALID_MODULE_SPEC);
            }
            config.modules.emplace_back(std::move(*binding));
        }
        // The server runs under a supervisor that restarts it, unless it is the one supervised
        if (!lsp_supervised_ && !get_env("GHOTI_LSP_NO_SUPERVISOR")) {
            std::vector<std::string> args;
            bool                     after_lsp{false};
            for (const auto* arg : gsl::span{argv_, static_cast<usize>(argc_)}.subspan(1)) {
                if (after_lsp) {
                    args.emplace_back(arg);
                } else {
                    after_lsp = std::string_view{arg} == "lsp";
                }
            }
            return stdx::make_box<cmd::lsp_supervisor>(error_stream_, std::move(args));
        }
        lsp::server_settings defaults{
            .analysis           = stdx::make_rc<const lsp::analysis_config>(std::move(config)),
            .inlay_hints        = {},
            .workspace_excludes = lsp_workspace_excludes_,
            .workspace_file_cap = static_cast<usize>(lsp_workspace_file_cap_),
        };
        return stdx::make_box<cmd::lsp_server>(
            error_stream_,
            std::chrono::milliseconds{lsp_debounce_ms_},
            std::move(defaults),
            lsp_log_file_.empty() ? stdx::none
                                  : stdx::option<std::filesystem::path>{lsp_log_file_});
    }

    if (build_obj_cmd->parsed()) {
        auto opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(
                build_obj_opts_, codegen::output_type::OBJECT, error_stream_)),
            codegen::output_type::OBJECT,
            error_stream_))};
        return stdx::make_box<cmd::build_obj>(std::move(opts), error_stream_);
    }

    if (build_exe_cmd->parsed()) {
        auto opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(
                build_exe_opts_, codegen::output_type::EXECUTABLE, error_stream_)),
            codegen::output_type::EXECUTABLE,
            error_stream_))};
        return stdx::make_box<cmd::build_exe>(std::move(opts), error_stream_);
    }

    if (build_lib_cmd->parsed()) {
        const auto type{build_lib_opts_.dynamic ? codegen::output_type::DYNAMIC_LIBRARY
                                                : codegen::output_type::STATIC_LIBRARY};
        auto       opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(build_lib_opts_, type, error_stream_)),
            type,
            error_stream_))};
        return stdx::make_box<cmd::build_lib>(std::move(opts), error_stream_);
    }

    if (fmt_cmd->parsed()) {
        auto opts{TRY(cmd::format::options::process_raw(fmt_opts_, error_stream_))};
        return stdx::make_box<cmd::formatter>(std::move(opts), error_stream_);
    }

    if (build_cmd->parsed()) {
        return stdx::make_box<cmd::package_cmd>(package_opts_, error_stream_);
    }
    if (new_cmd->parsed()) { return stdx::make_box<cmd::new_cmd>(new_opts_, error_stream_); }
    if (add_cmd->parsed()) { return stdx::make_box<cmd::add_cmd>(add_opts_, error_stream_); }

    // With no file to start from, `test` and `run` are the package's
    if (test_cmd->parsed() && test_opts_.input.empty()) {
        return stdx::make_box<cmd::package_cmd>(
            cmd::packages::options{.what         = cmd::packages::action::TEST,
                                   .artifact     = {},
                                   .profile      = test_profile_,
                                   .out_dir      = {},
                                   .from         = {},
                                   .shared       = test_opts_,
                                   .program_args = test_opts_.forwarded_args},
            error_stream_);
    }

    if (run_cmd->parsed() && (run_opts_.input.empty() || !run_bin_.empty())) {
        // Every positional is the program's once `--bin` names what runs
        auto program_args{run_opts_.forwarded_args};
        if (!run_opts_.input.empty()) {
            program_args.insert(program_args.begin(), run_opts_.input);
        }
        auto shared{run_opts_};
        shared.input.clear();
        return stdx::make_box<cmd::package_cmd>(
            cmd::packages::options{.what         = cmd::packages::action::RUN,
                                   .artifact     = run_bin_,
                                   .profile      = run_profile_,
                                   .out_dir      = {},
                                   .from         = {},
                                   .shared       = std::move(shared),
                                   .program_args = std::move(program_args)},
            error_stream_);
    }

    if (test_cmd->parsed()) {
        auto opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(
                test_opts_, codegen::output_type::EXECUTABLE, error_stream_)),
            codegen::output_type::EXECUTABLE,
            error_stream_))};
        TRY(require_source(opts, "test", error_stream_));
        return stdx::make_box<cmd::test_cmd>(std::move(opts), error_stream_);
    }

    if (run_cmd->parsed()) {
        auto opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(
                run_opts_, codegen::output_type::EXECUTABLE, error_stream_)),
            codegen::output_type::EXECUTABLE,
            error_stream_))};
        TRY(require_source(opts, "run", error_stream_));
        return stdx::make_box<cmd::run_cmd>(std::move(opts), error_stream_);
    }

    if (analyze_cmd->parsed()) {
        auto opts{TRY(cmd::build::options::process_raw(
            TRY(cmd::packages::in_package(
                analyze_opts_, codegen::output_type::OBJECT, error_stream_)),
            codegen::output_type::OBJECT,
            error_stream_))};
        TRY(require_source(opts, "analyze", error_stream_));
        // Nothing is written but the requested dumps
        opts.output_path.clear();
        return stdx::make_box<cmd::analyze_cmd>(std::move(opts), analyze_as_test_, error_stream_);
    }

    if (targets_cmd->parsed()) {
        cmd::info::targets_options opts{
            .target =
                targets_target_.empty() ? stdx::none : stdx::option<std::string>{targets_target_},
            .cpus     = targets_cpus_,
            .features = targets_features_,
            .json     = targets_json_,
        };
        return stdx::make_box<cmd::targets_cmd>(std::move(opts), error_stream_);
    }

    if (env_cmd->parsed()) {
        return stdx::make_box<cmd::env_cmd>(env_names_, error_stream_, std::cout, env_json_);
    }

    if (translate_c_cmd->parsed()) {
        auto opts{translate_c_opts_};
        if (!translate_c_target_.empty()) { opts.target.emplace(translate_c_target_); }
        if (!translate_c_output_.empty()) { opts.output.emplace(translate_c_output_); }
        return stdx::make_box<cmd::translate_c_cmd>(std::move(opts), error_stream_);
    }

    return fatal(error_stream_, "expected command argument", error::MISSING_SUBCOMMAND);
}

auto parser::setup_repl_subcmd() -> gsl::not_null<CLI::App*> {
    return app_.add_subcommand("repl", "Run the ghoti REPL");
}

auto parser::setup_lsp_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("lsp", "Run the ghoti language server over stdio")};
    sub->add_option("--debounce-ms",
                    lsp_debounce_ms_,
                    "Quiet milliseconds after an edit before the workspace is reanalyzed")
        ->default_val(lsp_debounce_ms_)
        ->check(CLI::NonNegativeNumber);
    sub->add_option("--workspace-exclude",
                    lsp_workspace_excludes_,
                    "Directory name to skip during workspace file discovery")
        ->default_val(lsp_workspace_excludes_);
    sub->add_option("--workspace-file-cap",
                    lsp_workspace_file_cap_,
                    "Maximum number of files to discover during workspace-wide file discovery")
        ->default_val(lsp_workspace_file_cap_)
        ->check(CLI::NonNegativeNumber);
    sub->add_flag("--supervised", lsp_supervised_, "Run as the server a supervisor restarts")
        ->group("");
    sub->add_option(
           "--log-file", lsp_log_file_, "Append what the server does to this file tee'd to stderr")
        ->type_name("FILE");
    sub->add_option("-m,--module",
                    lsp_analysis_opts_.module_raw_args,
                    "Register a library module (format: <name>,<path>)");
    sub->add_option("--target", lsp_analysis_opts_.target, "Target triple to analyze for");
    cmd::build::add_cpu_options(sub, lsp_analysis_opts_);
    cmd::build::add_mode_option(sub, lsp_analysis_opts_);
    cmd::build::add_policy_options(sub, lsp_analysis_opts_);
    cmd::build::add_c_header_options(sub, lsp_analysis_opts_.c_headers);
    return sub;
}

auto parser::setup_build_obj_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("build-obj", "Build an object file from source")};
    sub->add_option("input_files", build_obj_opts_.inputs, INPUT_FILES_HELP)->required();
    cmd::build::setup_flags(sub, build_obj_opts_, "Output object file (.o / .obj)");
    cmd::build::add_debug_info_options(sub, build_obj_opts_);
    return sub;
}

auto parser::setup_build_exe_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("build-exe", "Build an executable binary from source")};
    sub->add_option("input_files", build_exe_opts_.inputs, INPUT_FILES_HELP)->required();
    cmd::build::setup_flags(sub, build_exe_opts_, "Output executable binary");
    cmd::build::add_compiler_rt_option(sub, build_exe_opts_);
    cmd::build::add_strip_option(sub, build_exe_opts_);
    cmd::build::add_lto_option(sub, build_exe_opts_);
    cmd::build::add_debug_info_options(sub, build_exe_opts_);
    cmd::build::add_stack_size_option(sub, build_exe_opts_);
    return sub;
}

auto parser::setup_build_lib_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("build-lib", "Build a static or dynamic library from source")};
    sub->add_option("input_files", build_lib_opts_.inputs, INPUT_FILES_HELP)->required();
    sub->add_flag("--dynamic,--shared", build_lib_opts_.dynamic, "Build a dynamic / shared library")
        ->default_val(build_lib_opts_.dynamic);
    cmd::build::setup_flags(
        sub, build_lib_opts_, "Output library path (.a / .lib / .so / .dylib / .dll)");
    cmd::build::add_compiler_rt_option(sub, build_lib_opts_);
    cmd::build::add_strip_option(sub, build_lib_opts_);
    cmd::build::add_lto_option(sub, build_lib_opts_);
    cmd::build::add_debug_info_options(sub, build_lib_opts_);
    return sub;
}

auto parser::setup_run_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("run", "Build and run an executable from source")};
    sub->add_option("input_file",
                    run_opts_.input,
                    "Input source file (.gh); the package's executable when none is given");
    sub->add_option("--bin", run_bin_, "The package's executable to run, by artifact name");
    sub->add_option("--profile", run_profile_, "The package profile to build with")
        ->capture_default_str();
    sub->add_option("program_args", run_opts_.forwarded_args, "Arguments forwarded to the program");
    sub->add_option("-m,--module",
                    run_opts_.module_raw_args,
                    "Register a library module (format: <name>,<path>)");
    sub->add_option("--object", run_opts_.extra_objects, OBJECT_HELP);
    cmd::build::add_input_kind_options(sub, run_opts_);
    cmd::build::add_out_dir_option(sub, run_opts_);
    cmd::build::add_emit_flag(sub,
                              run_opts_.emit_h_path,
                              "--emit-h",
                              "Write a C header declaring the program's exports",
                              ".h");
    sub->add_option(
        "-L,--library-path", run_opts_.library_paths, "Add directory to library search paths");
    sub->add_option("-l,--library", run_opts_.libraries, "Link against library name");
    cmd::build::add_cpu_options(sub, run_opts_);
    cmd::build::add_mode_option(sub, run_opts_);
    cmd::build::add_policy_options(sub, run_opts_);
    cmd::build::add_error_limit_option(sub, run_opts_);
    cmd::build::add_compiler_rt_option(sub, run_opts_);
    cmd::build::add_strip_option(sub, run_opts_);
    cmd::build::add_lto_option(sub, run_opts_);
    cmd::build::add_debug_info_options(sub, run_opts_);
    cmd::build::add_c_runtime_options(sub, run_opts_);
    cmd::build::add_stack_size_option(sub, run_opts_);
    cmd::build::add_c_header_options(sub, run_opts_.c_headers);
    cmd::build::add_cache_dir_option(sub, run_opts_);
    cmd::build::add_feature_option(sub, run_opts_);
    return sub;
}

auto parser::setup_fmt_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("fmt", "Format ghoti source file and directories")};

    sub->add_option("files", fmt_opts_.input_paths, "Files or directories to format recursively");
    sub->add_flag("-w,--write", fmt_opts_.write_in_place, "Overwrite target files in-place");
    sub->add_flag("--check", fmt_opts_.check_only, "Checks formatting and errors on discrepancy");
    sub->add_flag("-v,--verbose",
                  fmt_opts_.verbose,
                  "Explain any file the formatter can't format without changing its meaning");
    sub->add_option("--stdin,--stdin-filepath",
                    fmt_opts_.stdin_filepath,
                    "Virtual file path when reading from stdin");
    sub->add_option("-m,--max-width", fmt_opts_.max_width, "Maximum column line width")
        ->default_val(fmt_opts_.max_width);
    sub->add_option(
           "-i,--indent-spaces", fmt_opts_.indent_spaces, "Number of spaces to use for indenting")
        ->default_val(fmt_opts_.indent_spaces);
    return sub;
}

auto parser::setup_analyze_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand(
        "analyze", "Check a program through semantic analysis without generating code")};
    sub->add_option("input_file", analyze_opts_.input, "Root source file (.gh)")->required();
    sub->add_flag("--test", analyze_as_test_, "Analyze the input as the root of a test build")
        ->default_val(analyze_as_test_);
    cmd::build::setup_analysis_flags(sub, analyze_opts_);
    // Nothing else about analyzing a file runs code that the file's package picks
    analyze_opts_.runs_scripts = false;
    sub->add_flag("--run-scripts",
                  analyze_opts_.runs_scripts,
                  "Run the package's build scripts where they have no current output, as a build "
                  "does");
    return sub;
}

auto parser::setup_targets_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("targets", "List the targets this compiler can build for")};
    sub->add_option("--target", targets_target_, "Target triple to describe instead of the host");
    sub->add_flag("--cpus", targets_cpus_, "List the CPU models '--cpu' accepts for the target");
    sub->add_flag(
        "--features", targets_features_, "List the CPU features '--features' accepts for it");
    sub->add_flag("--json", targets_json_, "Print one JSON object instead of text");
    return sub;
}

auto parser::setup_build_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("build", "Build the artifacts of the package in this folder")};
    auto& opts{package_opts_};
    sub->add_option("artifact", opts.artifact, "The one artifact to build, by name");
    sub->add_option("--profile", opts.profile, "The profile to build with")->capture_default_str();
    sub->add_option("-o,--out-dir",
                    opts.out_dir,
                    "Write the artifacts here, not in the package's 'ghoti-out/<profile>'")
        ->type_name("DIR");
    sub->add_option("--target", opts.shared.target, "Target triple");
    cmd::build::add_cpu_options(sub, opts.shared);
    cmd::build::add_policy_options(sub, opts.shared);
    cmd::build::add_error_limit_option(sub, opts.shared);
    cmd::build::add_cache_dir_option(sub, opts.shared);
    cmd::build::add_feature_option(sub, opts.shared);
    cmd::build::add_c_runtime_options(sub, opts.shared);
    cmd::build::add_stack_size_option(sub, opts.shared);
    using package::emit_kind;
    for (const auto& [flag, kind, what] :
         {std::tuple{"--emit-gir", emit_kind::GIR, "the GIR dump"},
          std::tuple{"--emit-uir", emit_kind::UIR, "the UIR every module lowers to"},
          std::tuple{"--emit-llvm-ir", emit_kind::LLVM_IR, "the LLVM IR"},
          std::tuple{"--emit-llvm-bc", emit_kind::LLVM_BC, "the LLVM bitcode"},
          std::tuple{"--emit-asm", emit_kind::ASM, "the native assembly"},
          std::tuple{"--emit-h", emit_kind::H, "a C header declaring the exports"}}) {
        sub->add_flag_callback(
            flag,
            [&opts, kind] { opts.emit.emplace_back(kind); },
            fmt::format("Write {} of each artifact beside it", what));
    }
    return sub;
}

auto parser::setup_new_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("new", "Write a new package in a folder of its own")};
    sub->add_option("name", new_opts_.name, "The package's name")->required();
    sub->add_option("--in", new_opts_.folder, "The folder to write it in, not one named after it")
        ->type_name("DIR");
    sub->add_flag("--lib", new_opts_.library, "Start with a library rather than a program");
    return sub;
}

auto parser::setup_add_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("add", "Add a dependency to the package in this folder")};
    sub->add_option("name", add_opts_.name, "The name to import it by, its own name when left out");
    sub->add_option("--path", add_opts_.path, "The folder of the package to depend on")
        ->type_name("DIR")
        ->required();
    return sub;
}

auto parser::setup_translate_c_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("translate-c",
                                  "Write the ghoti declarations for what a C header declares")};
    auto& opts{translate_c_opts_};
    sub->add_option("header", opts.header, "The C header to read")->required();
    sub->add_option("-o,--output", translate_c_output_, "Write the ghoti source to this file");
    sub->add_option("--target", translate_c_target_, "Target triple to read the header for");
    sub->add_option("-I", opts.include_dirs, "Add a directory to the include search");
    sub->add_option(
        "--isystem", opts.system_include_dirs, "Add a directory to the system include search");
    sub->add_option("-D", opts.defines, "Define a macro, as 'name' or 'name=value'");
    sub->add_option("-U", opts.undefines, "Undefine a macro");
    sub->add_option("--include", opts.forced_includes, "Read a file before the header");
    sub->add_option("--std", opts.standard, "The C standard to read the header as")
        ->capture_default_str();
    sub->add_flag("--no-system-includes",
                  opts.no_system_includes,
                  "Leave this machine's C library and SDK headers out of the search");
    sub->add_option("--allow", opts.allow, "Keep only the declarations a pattern names");
    sub->add_option("--block", opts.block, "Leave out the declarations a pattern names");
    sub->add_option("--lib", opts.library, "The library the declarations are linked from");
    sub->add_flag("--no-nullability",
                  opts.no_nullability,
                  "Keep a '_Nonnull' pointer a pointer instead of a reference");
    sub->add_flag("--no-doc-comments", opts.no_doc_comments, "Leave C's comments out");
    sub->add_flag("--no-layout-checks",
                  opts.no_layout_checks,
                  "Leave out the assertions that each record is laid out as C's is");
    sub->add_flag(
        "--strict", opts.strict, "Fail when anything the header declares can't be translated");
    sub->add_option("clang_args", opts.clang_args, "Arguments after '--', handed to clang as is");
    return sub;
}

auto parser::setup_env_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand(
        "env", "Print the compiler's version, host target and library locations")};
    sub->add_option("names", env_names_, "Print only the values of these names, one per line");
    sub->add_flag("--json", env_json_, "Print one JSON object of name to value instead of lines");
    return sub;
}

auto parser::setup_test_subcmd() -> gsl::not_null<CLI::App*> {
    auto* sub{app_.add_subcommand("test", "Run tests in ghoti source tree")};
    sub->add_option("input_file",
                    test_opts_.input,
                    "Root source file (.gh); the package's tests when none is given");
    sub->add_option("--profile", test_profile_, "The package profile to build with")
        ->capture_default_str();
    cmd::build::setup_flags(sub, test_opts_, "Output test binary path");
    cmd::build::add_compiler_rt_option(sub, test_opts_);
    cmd::build::add_strip_option(sub, test_opts_);
    cmd::build::add_lto_option(sub, test_opts_);
    cmd::build::add_debug_info_options(sub, test_opts_);
    cmd::build::add_stack_size_option(sub, test_opts_);
    sub->add_option("--filter",
                    test_opts_.test_filters,
                    "Build only the tests whose name contains this text; repeatable")
        ->allow_extra_args(false)
        ->multi_option_policy(CLI::MultiOptionPolicy::TakeAll);
    sub->add_option(
        "test_args", test_opts_.forwarded_args, "Arguments forwarded to the test executable");
    return sub;
}

} // namespace ghoti::clap
