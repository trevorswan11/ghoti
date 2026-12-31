#include "driver/cmd/build/options.hh"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <ostream>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "codegen/backend.hh"
#include "codegen/c_library.hh"
#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/linker.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/c_headers.hh"
#include "ghoti/config.h"
#include "gir/module.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "runtime/compiler_rt.hh"
#include "sema/astgen/astgen.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "sema/uir/dumper.hh"
#include "sema/warnings.hh"
#include "support/env.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "target/options.hh"

namespace ghoti::cmd::build {

namespace {

// `unused, unused-mut, deprecated`, each family once
[[nodiscard]] auto warning_names() -> std::string {
    std::vector<std::string_view> names;
    for (const auto& warning : sema::WARNINGS) {
        if (!std::ranges::contains(names, warning.family)) { names.emplace_back(warning.family); }
    }
    return fmt::format("{}", fmt::join(names, ", "));
}

// `--error-limit 0` is the default and means no limit
[[nodiscard]] auto error_limit_of(usize raw) -> stdx::option<usize> {
    if (raw == 0) { return stdx::none; }
    return raw;
}

// Those of std, whose every declaration is checked only when the program is a part of it
[[nodiscard]] auto library_modules(const mod::module_manager&                    manager,
                                   gsl::span<const sema::astgen::lowered_module> lowered,
                                   const mod::module_t&                          root) {
    decltype(sema::analyze_options::checked_before) out;
    const auto library{manager.find_loaded_library_module("std")};
    if (!library) { return out; }
    const auto folder{library->path.parent_path()};
    const auto inside{[&](const mod::module_t& m) {
        const auto rel{m.path.lexically_relative(folder)};
        return !rel.empty() && *rel.begin() != "..";
    }};
    if (inside(root)) { return out; }
    for (const auto& item : lowered) {
        if (inside(*item.source)) { out.insert(item.source.get()); }
    }
    return out;
}

} // namespace

auto parse_optimize_mode(std::string_view name) -> stdx::option<sema::optimize_mode> {
    for (const auto mode : {sema::optimize_mode::DEBUG,
                            sema::optimize_mode::RELEASE_SAFE,
                            sema::optimize_mode::RELEASE_FAST,
                            sema::optimize_mode::RELEASE_SMALL}) {
        if (sema::optimize_mode_name(mode) == name) { return mode; }
    }
    return stdx::none;
}

auto mode_opt_level(sema::optimize_mode mode) -> target::opt_level {
    switch (mode) {
    case sema::optimize_mode::DEBUG:         return target::opt_level::O0;
    case sema::optimize_mode::RELEASE_SAFE:  return target::opt_level::O2;
    case sema::optimize_mode::RELEASE_FAST:  return target::opt_level::O3;
    case sema::optimize_mode::RELEASE_SMALL: return target::opt_level::Oz;
    }
    return target::opt_level::O0;
}

auto mode_has_runtime_safety(sema::optimize_mode mode) -> bool {
    return mode == sema::optimize_mode::DEBUG || mode == sema::optimize_mode::RELEASE_SAFE;
}

auto parse_warning_levels(gsl::span<const std::string> written)
    -> stdx::result<sema::warning_levels, std::string> {
    sema::warning_levels levels;
    for (const std::string_view setting : written) {
        const auto equals{setting.find('=')};
        const auto level{equals == std::string_view::npos
                             ? stdx::none
                             : sema::parse_warning_level(setting.substr(equals + 1))};
        if (!level) {
            return stdx::err{fmt::format("invalid warning setting '{}'; expected "
                                         "'<warning>=warn', '<warning>=error' or "
                                         "'<warning>=ignore'",
                                         setting)};
        }
        // `unused,unused-mut=ignore` sets several at once
        for (const auto part : setting.substr(0, equals) | std::views::split(',')) {
            const std::string_view family{part};
            if (!levels.set(family, *level)) {
                return stdx::err{fmt::format("unknown warning '{}'; the warnings are {}, and 'all' "
                                             "for every one",
                                             family,
                                             warning_names())};
            }
        }
    }
    return levels;
}

auto parse_module_binding(std::string_view raw) -> stdx::option<module_binding> {
    const auto comma{raw.find(',')};
    if (comma == std::string_view::npos || comma == 0 || comma + 1 >= raw.size()) {
        return stdx::none;
    }
    return module_binding{.name = std::string{raw.substr(0, comma)},
                          .path = std::filesystem::path{raw.substr(comma + 1)}};
}

auto add_compiler_rt_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_flag("--no-compiler-rt",
                   opts.no_compiler_rt,
                   "Don't build or link the compiler builtins from lib/compiler_rt")
        ->default_val(opts.no_compiler_rt);
}

auto add_feature_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--feature",
                     opts.enabled_features,
                     "Turn on a feature, which '@cfg(feature.<name>)' then reports; repeatable")
        ->allow_extra_args(false)
        ->multi_option_policy(CLI::MultiOptionPolicy::TakeAll);
    subcmd->add_flag("--no-default-features",
                     opts.no_default_features,
                     "Leave the package's default features off");
}

auto add_strip_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd->add_flag("--strip",
                     opts.strip,
                     "Leave the symbol table out of the linked executable or dynamic library");
}

auto add_lto_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd->add_flag("--lto",
                     opts.lto,
                     "Optimize the program and its C sources together as they link, in a release "
                     "mode. An object or static library is still native code");
}

auto add_debug_info_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd->add_flag("--debug-info",
                     opts.debug_info,
                     "Keep debug info for a debugger: on in debug mode, off in a release mode");
    subcmd->add_flag("--no-debug-info", opts.no_debug_info, "Leave debug info out, in any mode");
}

auto add_c_runtime_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option(
            "--c-runtime",
            opts.c_runtime,
            "Which C runtime the link brings: detect (the target's own when an input needs "
            "it), none, libc (the target's own regardless) or mingw (on windows-gnu)")
        ->check(CLI::IsMember({"detect", "none", "libc", "mingw"}))
        ->default_str("detect");
    subcmd
        ->add_option("--mingw-dir",
                     opts.mingw_dir,
                     "The MinGW lib directory (holding crt2.o) that runtime comes from, in place "
                     "of the one that ships with ghoti")
        ->type_name("DIR");
    subcmd
        ->add_option("--libc-dir",
                     opts.libc_dir,
                     "The folder (holding crt1.o and libc) a Linux link takes its C library "
                     "from, in place of this machine's own")
        ->type_name("DIR");
}

auto add_stack_size_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--stack-size",
                     opts.stack_size,
                     "How far the executable's stack may grow, in bytes or with a unit like 32MiB. "
                     "16MiB by default, or 1MiB on wasm")
        ->transform(CLI::AsSizeValue(false))
        ->check(CLI::PositiveNumber)
        ->type_name("SIZE");
}

auto add_mode_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("-M,--mode",
                     opts.mode,
                     "Build mode: debug (default), release_safe, release_fast, or release_small")
        ->default_val(opts.mode);
}

namespace {

[[nodiscard]] auto drawn_seed() -> u64 {
    std::random_device device;
    return (u64{device()} << 32U) | u64{device()};
}

// A seed written in decimal or `0x` hex
[[nodiscard]] auto written_seed(std::string_view raw) -> stdx::option<u64> {
    const bool hex{raw.starts_with("0x") || raw.starts_with("0X")};
    return string_utils::parse_int<u64>(hex ? stdx::string::substr(raw, 2) : raw,
                                        hex ? u8{16} : u8{10});
}

} // namespace

auto layout_seed_of(std::string_view raw, std::ostream& error_stream)
    -> stdx::result<stdx::option<u64>, clap::error> {
    if (raw.empty()) { return stdx::option<u64>{}; }
    if (raw == "random") {
        const auto seed{drawn_seed()};
        clap::information(error_stream,
                          fmt::format("info: the layout seed is {0}; pass "
                                      "`--randomize-layout={0}` to repeat this build",
                                      seed));
        return stdx::option<u64>{seed};
    }
    if (const auto seed{written_seed(raw)}) { return seed; }
    return clap::fatal(error_stream,
                       fmt::format("invalid layout seed '{}'; expected a number or 'random'", raw),
                       clap::error::INVALID_LAYOUT_SEED);
}

auto comptime_seed_of(std::string_view raw, std::ostream& error_stream)
    -> stdx::result<u64, clap::error> {
    if (raw.empty()) { return sema::DEFAULT_COMPTIME_SEED; }
    if (raw == "random") {
        const auto seed{drawn_seed()};
        clap::information(
            error_stream,
            fmt::format("info: the compile-time seed is {0}; pass `--comptime-seed {0}` "
                        "to repeat this build",
                        seed));
        return seed;
    }

    if (const auto seed{written_seed(raw)}) { return *seed; }
    return clap::fatal(
        error_stream,
        fmt::format("invalid compile-time seed '{}'; expected a number or 'random'", raw),
        clap::error::INVALID_COMPTIME_SEED);
}

auto add_policy_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--comptime-seed",
                     opts.comptime_seed,
                     "The seed `@comptimeSeed()` gives compile-time code: a number, or 'random' "
                     "to draw one and print it")
        ->type_name("N|random");
    subcmd->add_flag("--randomize-layout{random}",
                     opts.randomize_layout,
                     "Shuffles the fields of every default-layout struct, tuple and closure from "
                     "a seed, to find code that depends on their order: '=N', or bare to draw "
                     "one and print it");
    subcmd->add_option("-W,--warning",
                       opts.warnings,
                       fmt::format("How a warning is reported, as '<warning>=warn|error|ignore'. "
                                   "Later ones win, and several warnings share a level as "
                                   "'a,b=ignore'. The warnings are {}, and 'all' for every one",
                                   warning_names()));
}

auto add_input_kind_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--assembly",
                     opts.assembly_inputs,
                     "Assemble and link a file as assembly, whatever its extension")
        ->type_name("FILE");
    subcmd
        ->add_option("--llvm-ir",
                     opts.ir_inputs,
                     "Compile and link a file as LLVM IR or bitcode, whatever its extension")
        ->type_name("FILE");
}

auto add_error_limit_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--error-limit",
                     opts.error_limit,
                     "Stop printing errors after N, then say how many more there were (0 for all)")
        ->type_name("N")
        ->default_val(opts.error_limit);
}

namespace {

using codegen::input_kind;

// Whether an artifact of `type` can have an input of `kind` in it
[[nodiscard]] auto holds_input(codegen::output_type type, input_kind kind) -> bool {
    if (kind == input_kind::SHARED_LIBRARY) {
        return type != codegen::output_type::OBJECT && type != codegen::output_type::STATIC_LIBRARY;
    }
    return kind != input_kind::ARCHIVE || type != codegen::output_type::OBJECT;
}

// What a build's inputs can't be together, for the artifact it makes
[[nodiscard]] auto check_inputs(const std::filesystem::path& source,
                                gsl::span<const build_input> others,
                                const raw_options&           raw,
                                codegen::output_type         type,
                                std::ostream& error_stream) -> stdx::result<void, clap::error> {
    const auto conflict{[&](std::string message) {
        return clap::fatal(error_stream, std::move(message), clap::error::CONFLICTING_OPTIONS);
    }};
    const auto first_of{[&](input_kind kind) -> stdx::option<const build_input&> {
        const auto at{std::ranges::find(others, kind, &build_input::kind)};
        if (at == others.end()) { return stdx::none; }
        return *at;
    }};

    if (type == codegen::output_type::OBJECT) {
        // An object holds code, which a library only points a linker at
        for (const auto kind : {input_kind::ARCHIVE, input_kind::SHARED_LIBRARY}) {
            if (const auto library{first_of(kind)}) {
                return conflict(fmt::format("an object file can't hold the library '{}'; link it "
                                            "into the program that uses the object",
                                            library->path.string()));
            }
        }
        if (source.empty() && others.size() == 1 && !codegen::is_compiled_input(others[0].kind)) {
            return conflict(fmt::format("'{}' is already built, and build-obj was given nothing "
                                        "to build or to merge with it",
                                        others[0].path.string()));
        }
    }

    if (type == codegen::output_type::STATIC_LIBRARY) {
        if (const auto shared{first_of(input_kind::SHARED_LIBRARY)}) {
            return conflict(fmt::format("a static library's members are objects, and '{}' is a "
                                        "shared library; link it into the program that uses the "
                                        "library",
                                        shared->path.string()));
        }
    }

    if (!source.empty()) { return {}; }
    for (const auto& [flag, path] : {std::pair{"--emit-gir", &raw.emit_gir_path},
                                     std::pair{"--emit-uir", &raw.emit_uir_path},
                                     std::pair{"--emit-h", &raw.emit_h_path}}) {
        if (!*path) { continue; }
        return conflict(
            fmt::format("'{}' dumps a ghoti program, and no ghoti source was given", flag));
    }
    // LLVM IR is the one other input there is IR and assembly of to show
    const bool one_module{others.size() == 1 && others[0].kind == input_kind::LLVM_IR};
    for (const auto& [flag, path] : {std::pair{"--emit-llvm-ir", &raw.emit_llvm_ir_path},
                                     std::pair{"--emit-llvm-bc", &raw.emit_llvm_bc_path},
                                     std::pair{"--emit-asm", &raw.emit_asm_path}}) {
        if (!*path || one_module) { continue; }
        return conflict(fmt::format("'{}' shows one program's code, which with no ghoti source "
                                    "is a single LLVM IR input",
                                    flag));
    }
    return {};
}

} // namespace

auto options::local_cache_dir() const -> std::filesystem::path {
    std::error_code ec;
    // A build of other files alone has no source to find a project from
    const auto folder{input_path.empty() ? std::filesystem::current_path(ec)
                                         : std::filesystem::absolute(input_path, ec).parent_path()};
    return file_cache::local_dir(folder, cache_dir);
}

auto options::other_inputs() const -> std::vector<build_input> {
    std::vector<build_input> inputs;
    inputs.reserve(extra_objects.size() + assembly_inputs.size() + ir_inputs.size());
    for (const auto& path : extra_objects) {
        inputs.emplace_back(path, codegen::input_kind_of(path));
    }
    for (const auto& path : assembly_inputs) { inputs.emplace_back(path, input_kind::ASSEMBLY); }
    for (const auto& path : ir_inputs) { inputs.emplace_back(path, input_kind::LLVM_IR); }
    return inputs;
}

auto options::process_raw(const raw_options&   raw,
                          codegen::output_type type,
                          std::ostream&        error_stream) -> stdx::result<options, clap::error> {
    codegen::optimizer_options opt_opts{
        .debug_logging = raw.debug_passes,
        .time_passes   = raw.time_passes,
    };
    if (raw.codegen_units != 0) { opt_opts.codegen_units = raw.codegen_units; }

    const auto mode{parse_optimize_mode(raw.mode)};
    if (!mode) {
        return clap::fatal(error_stream,
                           fmt::format("invalid build mode '{}'; expected debug, "
                                       "release_safe, release_fast, or release_small",
                                       raw.mode),
                           clap::error::INVALID_OPTIMIZATION);
    }
    opt_opts.level = mode_opt_level(*mode);
    const auto comptime_seed{TRY(comptime_seed_of(raw.comptime_seed, error_stream))};
    const auto layout_seed{TRY(layout_seed_of(raw.randomize_layout, error_stream))};
    // Only a linked image is optimized across its inputs, and only when it is optimized at all
    const bool links{type == codegen::output_type::EXECUTABLE ||
                     type == codegen::output_type::DYNAMIC_LIBRARY};
    const bool lto{raw.lto && links && opt_opts.level != target::opt_level::O0};
    opt_opts.lto = lto;

    if (raw.debug_info && raw.no_debug_info) {
        return clap::fatal(error_stream,
                           "--debug-info and --no-debug-info can't both be given",
                           clap::error::CONFLICTING_OPTIONS);
    }
    // A stripped image keeps nothing only a debugger reads, debug info least of all
    if (raw.strip && raw.debug_info) {
        clap::warning(error_stream, "--strip leaves out the debug info --debug-info asks for");
    }
    const bool debug_info{!raw.strip && !raw.no_debug_info &&
                          (raw.debug_info || *mode == sema::optimize_mode::DEBUG)};
    opt_opts.debug_info = debug_info;

    auto warnings{parse_warning_levels(raw.warnings)};
    if (!warnings) {
        return clap::fatal(error_stream, warnings.error(), clap::error::INVALID_WARNING);
    }

    if (!raw.target.empty()) {
        if (const auto problem{codegen::unsupported_target(raw.target)}) {
            return clap::fatal(
                error_stream,
                fmt::format("{}; 'ghoti targets' lists what this compiler builds for", *problem),
                clap::error::INVALID_TARGET);
        }
    }

    const auto refuse{[&](const std::string& message) {
        return clap::fatal(error_stream, message, clap::error::UNSUPPORTED_INPUT);
    }};

    // Positional inputs link ahead of `--object` ones, in the order written
    std::filesystem::path              input_path;
    std::vector<std::filesystem::path> extra_objects;
    extra_objects.reserve(raw.inputs.size() + raw.extra_objects.size());
    std::vector<std::string> positional;
    if (!raw.input.empty()) { positional.emplace_back(raw.input); }
    positional.insert(positional.end(), raw.inputs.begin(), raw.inputs.end());
    for (const auto& written : positional) {
        const auto kind{codegen::input_kind_of(written)};
        if (const auto refused{codegen::refused_input(written, kind)}) { return refuse(*refused); }
        if (kind != codegen::input_kind::GHOTI) {
            extra_objects.emplace_back(written);
            continue;
        }
        if (!input_path.empty()) {
            return clap::fatal(
                error_stream,
                fmt::format("'{}' and '{}' are both ghoti source files, and a build starts "
                            "from one; the rest of a program is reached by its imports",
                            input_path.string(),
                            written),
                clap::error::CONFLICTING_OPTIONS);
        }
        input_path = written;
    }
    for (const auto& written : raw.extra_objects) {
        if (const auto refused{codegen::refused_input(written, codegen::input_kind_of(written))}) {
            return refuse(*refused);
        }
        extra_objects.emplace_back(written);
    }

    std::vector<std::filesystem::path> later_libraries;
    for (const auto& written : raw.package_inputs) {
        const auto kind{codegen::input_kind_of(written)};
        if (const auto refused{codegen::refused_input(written, kind)}) { return refuse(*refused); }
        (holds_input(type, kind) ? extra_objects : later_libraries).emplace_back(written);
    }

    options inputs_only{.extra_objects = extra_objects};
    for (const auto& written : raw.assembly_inputs) {
        inputs_only.assembly_inputs.emplace_back(written);
    }
    for (const auto& written : raw.ir_inputs) { inputs_only.ir_inputs.emplace_back(written); }
    const auto others{inputs_only.other_inputs()};
    TRY(check_inputs(input_path, others, raw, type, error_stream));

    // An artifact and what's written beside it, as its debug info, go to `ghoti-out` here
    const auto& named{input_path.empty() && !others.empty() ? others.front().path : input_path};
    const std::filesystem::path out_dir{raw.out_dir.empty() ? std::string{DEFAULT_OUTPUT_DIR}
                                                            : raw.out_dir};
    std::filesystem::path       output_path;
    if (raw.output.empty()) {
        output_path = out_dir / named.filename();
        const auto default_ext{codegen::get_default_output_extension(
            type, raw.target.empty() ? stdx::none : stdx::option<std::string_view>{raw.target})};
        if (default_ext.empty()) {
            output_path.replace_extension("");
        } else {
            output_path.replace_extension(default_ext);
        }
    } else {
        output_path = raw.output;
    }

    target::target_options target_opts{
        .triple_str = raw.target.empty() ? stdx::none : stdx::option<std::string>{raw.target},
        .cpu        = raw.cpu.empty() ? "generic" : raw.cpu,
        .features   = raw.features,
        .level      = opt_opts.level,
    };

    std::vector<module_binding> modules;
    for (const auto& raw_mod : raw.module_raw_args) {
        auto binding{parse_module_binding(raw_mod)};
        if (!binding) {
            return clap::fatal(
                error_stream,
                fmt::format("invalid module format '{}', expected '<name>,<path>'", raw_mod),
                clap::error::INVALID_MODULE_SPEC);
        }
        modules.emplace_back(std::move(*binding));
    }

    std::vector<std::filesystem::path> library_paths;
    library_paths.reserve(raw.library_paths.size());
    for (const auto& dir : raw.library_paths) { library_paths.emplace_back(dir); }

    // A dump named with no file goes beside the program, named for it
    using emit_path = stdx::option<std::filesystem::path>;
    const auto emitted{
        [&](const stdx::option<std::string>& written, std::string_view extension) -> emit_path {
            if (!written) { return stdx::none; }
            if (!written->empty()) { return std::filesystem::path{*written}; }
            const auto program{raw.output.empty() ? named.stem() : output_path.stem()};
            return output_path.parent_path() / fmt::format("{}{}", program.string(), extension);
        }};
    emit_path emit_gir_path{emitted(raw.emit_gir_path, ".gir")};
    emit_path emit_uir_path{emitted(raw.emit_uir_path, ".uir")};
    emit_path emit_llvm_ir_path{emitted(raw.emit_llvm_ir_path, ".ll")};
    emit_path emit_llvm_bc_path{emitted(raw.emit_llvm_bc_path, ".bc")};
    emit_path emit_asm_path{emitted(raw.emit_asm_path, ".s")};
    emit_path emit_h_path{emitted(raw.emit_h_path, ".h")};

    stdx::option<std::filesystem::path> cache_dir;
    if (!raw.cache_dir.empty()) { cache_dir.emplace(raw.cache_dir); }

    stdx::option<std::filesystem::path> mingw_dir;
    if (!raw.mingw_dir.empty()) { mingw_dir.emplace(std::filesystem::absolute(raw.mingw_dir)); }
    stdx::option<std::filesystem::path> libc_dir;
    if (!raw.libc_dir.empty()) { libc_dir.emplace(std::filesystem::absolute(raw.libc_dir)); }

    return options{
        .input_path        = std::move(input_path),
        .output_path       = std::move(output_path),
        .target_opts       = std::move(target_opts),
        .opt_opts          = std::move(opt_opts),
        .modules           = std::move(modules),
        .extra_objects     = std::move(extra_objects),
        .later_libraries   = std::move(later_libraries),
        .assembly_inputs   = std::move(inputs_only.assembly_inputs),
        .ir_inputs         = std::move(inputs_only.ir_inputs),
        .library_paths     = std::move(library_paths),
        .libraries         = raw.libraries,
        .forwarded_args    = raw.forwarded_args,
        .test_filters      = raw.test_filters,
        .packages          = raw.packages,
        .enabled_features  = raw.enabled_features,
        .declared_features = raw.declared_features,
        .dynamic           = raw.dynamic,
        .compiler_rt       = !raw.no_compiler_rt,
        .strip             = raw.strip,
        .lto               = lto,
        .debug_info        = debug_info,
        .c_runtime  = codegen::parse_c_runtime(raw.c_runtime).value_or(codegen::c_runtime::DETECT),
        .mingw_dir  = std::move(mingw_dir),
        .libc_dir   = std::move(libc_dir),
        .stack_size = raw.stack_size == 0 ? stdx::none : stdx::option<u64>{raw.stack_size},
        .mode       = *mode,
        .runtime_safety    = mode_has_runtime_safety(*mode),
        .warnings          = *warnings,
        .error_limit       = error_limit_of(raw.error_limit),
        .comptime_seed     = comptime_seed,
        .layout_seed       = layout_seed,
        .output_explicit   = !raw.output.empty(),
        .emit_gir_path     = std::move(emit_gir_path),
        .emit_llvm_ir_path = std::move(emit_llvm_ir_path),
        .emit_llvm_bc_path = std::move(emit_llvm_bc_path),
        .emit_asm_path     = std::move(emit_asm_path),
        .emit_uir_path     = std::move(emit_uir_path),
        .emit_h_path       = std::move(emit_h_path),
        .cache_dir         = std::move(cache_dir),
        .c_headers         = raw.c_headers,
        .check_all         = raw.check_all,
        .recover_syntax    = raw.recover_syntax,
    };
}

auto options::use_temp_executable_output(std::string_view tag) -> void {
    const auto default_ext{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE,
                                                                 target_opts.triple_str)};
    output_path  = tempfile::make_temp_path(tag);
    keeps_output = false;
    if (!default_ext.empty()) { output_path.replace_extension(default_ext); }
}

auto options::make_output_path_absolute() -> void {
    if (output_path.empty() || !output_path.is_relative()) { return; }
    std::error_code ec;
    if (auto abs{std::filesystem::absolute(output_path, ec)}; !ec) { output_path = std::move(abs); }
}

compilation::compilation(options& opts, std::ostream& error_stream)
    : opts_{opts}, error_stream_{error_stream}, manager_{loader_},
      c_headers_{opts_.c_headers,
                 opts_.target_opts.triple_str.value_or(std::string{}),
                 opts_.local_cache_dir()},
      ctx_{manager_, error_stream_, true, opts_.target_opts} {
    manager_.set_c_headers(c_headers_);
    manager_.set_packages(opts_.packages);
    ctx_.runtime_safety                 = opts_.runtime_safety;
    ctx_.warnings                       = opts_.warnings;
    ctx_.test_filters                   = opts_.test_filters;
    ctx_.features                       = opts_.enabled_features;
    ctx_.declared_features              = opts_.declared_features;
    ctx_.build_mode                     = opts_.mode;
    ctx_.comptime_seed                  = opts_.comptime_seed;
    ctx_.target_info.layout.layout_seed = opts_.layout_seed;
    if (opts_.emit_h_path) { ctx_.c_header_name = opts_.emit_h_path->filename().string(); }
    ctx_.c_header_shared = opts_.dynamic;
    manager_.set_error_limit(opts_.error_limit);
    // Spawned children resolve a bare relative name via PATH, so pin the output path first
    opts_.make_output_path_absolute();
}

auto compilation::analyze(bool for_test_executable) -> stdx::result<analyzed_module, clap::error> {
    TRY(validate_input_path());
    TRY(ensure_output_directory());
    TRY(prepare_link_inputs());
    TRY(settle_c_library());
    TRY(setup_module_manager());
    const auto lowered{TRY(run_astgen(for_test_executable))};
    return run_sema(lowered, for_test_executable);
}

auto compilation::run_astgen(bool for_test_executable)
    -> stdx::result<std::vector<sema::astgen::lowered_module>, clap::error> {
    // The program's files, and the entry code's when it gets one, are parsed together up front
    std::vector<std::filesystem::path> reached{opts_.input_path};
    if (for_test_executable || ctx_.entry_point) {
        if (const auto start{mod::find_start()}) { reached.emplace_back(*start); }
    }
    manager_.parse_ahead(reached);

    auto root{manager_.try_get_file_module(opts_.input_path)};
    if (!root) {
        return clap::fatal(error_stream_,
                           root.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                           clap::error::COMPILATION_FAILED);
    }
    if ((*root)->is_errored()) {
        if (!opts_.recover_syntax) {
            manager_.print_all_diagnostics(error_stream_);
            return stdx::err{clap::error::COMPILATION_FAILED};
        }
        // What the parser recovered is lowered, and `run_sema` fails the check afterwards
        (*root)->state = mod::module_state::PARSED;
    }

    const auto lower{[&] -> stdx::result<std::vector<sema::astgen::lowered_module>, clap::error> {
        auto cfg{sema::cfg_context::from(ctx_)};
        cfg.testing = cfg.testing || for_test_executable;
        auto made{sema::astgen::lower_reachable(
            **root, {.cfg = cfg, .modules = manager_, .lenient = opts_.recover_syntax})};

        if (for_test_executable || ctx_.entry_point) {
            if (auto attached{sema::astgen::lower_start({.cfg = cfg, .modules = manager_}, made)};
                !attached) {
                return clap::fatal(
                    error_stream_, attached.error(), clap::error::COMPILATION_FAILED);
            }
        }
        return made;
    }};
    auto       lowered{TRY(lower())};
    // A library only the source names can bring the C library too, which `@cfg` then has to say
    if (TRY(settle_source_libraries(lowered))) { lowered = TRY(lower()); }

    if (opts_.emit_uir_path) {
        std::string text;
        for (const auto& item : lowered) {
            text += fmt::format("module {}\n{}\n",
                                path_utils::display(item.source->path),
                                sema::uir::dump(item.result.uir));
        }
        std::ofstream out{*opts_.emit_uir_path, std::ios::binary | std::ios::trunc};
        fmt::print(out, "{}", text);
        if (!out) {
            return clap::fatal(error_stream_,
                               fmt::format("could not write UIR to '{}'",
                                           path_utils::display(*opts_.emit_uir_path)),
                               clap::error::IO_ERROR);
        }
    }

    // AstGen's errors are the module's own, printed like any others
    bool failed{false};
    for (auto& item : lowered) {
        if (item.result.diagnostics.empty()) { continue; }
        failed = true;
        if (const auto mod{manager_.find_file_module(item.source->path)}) {
            mod->absorb_sema_diagnostics(std::move(item.result.diagnostics));
        }
    }
    // A module that failed to parse is skipped by lowering, but still fails the build
    if (!opts_.recover_syntax && (failed || manager_.any_errored())) {
        manager_.print_all_diagnostics(error_stream_);
        return stdx::err{clap::error::COMPILATION_FAILED};
    }
    return lowered;
}

auto compilation::run_sema(gsl::span<const sema::astgen::lowered_module> lowered,
                           bool for_test_executable) -> stdx::result<analyzed_module, clap::error> {
    ctx_.testing = ctx_.testing || for_test_executable;
    const auto root{*manager_.try_get_file_module(opts_.input_path)};
    auto       out{sema::analyze(ctx_,
                                 {.root = root.get(), .modules = lowered},
                                 {.check_all      = opts_.check_all,
                                  .checked_before = library_modules(manager_, lowered, *root)})};

    // Each warning is its own module's, printed before any error
    for (auto& w : out.warnings) {
        auto& owner{
            w.origin()
                .and_then([&](const mod::module_t& m) { return manager_.find_file_module(m.path); })
                .value_or(*root)};
        owner.warnings.emplace_back(std::move(w));
    }
    manager_.print_all_warnings(error_stream_);

    // A recovered module is checked like any other, and its syntax errors still fail the check
    const bool unreadable{opts_.recover_syntax && manager_.fail_recovered()};
    if (!out.succeeded() || unreadable || (opts_.recover_syntax && manager_.any_errored())) {
        // Each diagnostic is its own module's, printed with that module's others
        for (const auto& d : out.diagnostics) {
            auto&             owner{d.origin()
                                        .and_then([&](const mod::module_t& m) {
                                return manager_.find_file_module(m.path);
                                        })
                                        .value_or(*root)};
            sema::diagnostics single{};
            single.push_back(d);
            owner.absorb_sema_diagnostics(std::move(single));
        }
        manager_.print_all_diagnostics(error_stream_);
        return stdx::err{clap::error::COMPILATION_FAILED};
    }
    if (opts_.emit_h_path && out.c_header) {
        std::ofstream header{*opts_.emit_h_path, std::ios::binary | std::ios::trunc};
        fmt::print(header, "{}", *out.c_header);
        if (!header) {
            return clap::fatal(error_stream_,
                               fmt::format("could not write the C header to '{}'",
                                           path_utils::display(*opts_.emit_h_path)),
                               clap::error::IO_ERROR);
        }
    }
    return std::make_pair(root, std::move(*out.gir));
}

namespace {

// Files a process that skips teardown still removes, by the statics it does destroy as it exits
struct exit_removed {
    std::vector<std::filesystem::path> paths;

    ~exit_removed() {
        for (const auto& path : paths) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

auto remove_at_exit(const std::filesystem::path& path) -> void {
    static exit_removed removed;
    removed.paths.emplace_back(path);
}

} // namespace

auto compilation::prepare_link_inputs() -> stdx::result<void, clap::error> {
    if (link_inputs_) { return {}; }
    const auto others{opts_.other_inputs()};
    auto&      inputs{link_inputs_.emplace()};
    inputs.reserve(others.size());
    for (const auto& input : others) {
        if (!codegen::is_compiled_input(input.kind)) {
            inputs.emplace_back(input.path);
            continue;
        }
        if (!path_utils::is_file(input.path)) {
            return clap::fatal(error_stream_,
                               fmt::format("file '{}' not found", input.path.string()),
                               clap::error::FILE_NOT_FOUND);
        }
        if (input.kind == codegen::input_kind::C_SOURCE) {
            inputs.emplace_back(TRY(compile_c(input.path)));
            c_objects_.emplace_back(inputs.back());
            continue;
        }
        // Kept out of the output's directory, which may be one only the output may be written to
        auto object{tempfile::make_temp_path("input")};
        object += ".o";
        const auto& kept{
            compiled_inputs_.emplace_back(stdx::make_box<tempfile>(std::in_place, object))};
        if (skips_teardown()) { remove_at_exit(object); }
        if (auto built{codegen::compile_foreign_input(
                input.path, input.kind, opts_.target_opts, opts_.opt_opts, kept->path)};
            !built) {
            return report_codegen_error(error_stream_, built.error());
        }
        inputs.emplace_back(kept->path);
    }
    return {};
}

auto compilation::settle_c_library() -> stdx::result<void, clap::error> {
    auto                               linker_opts{linker_options()};
    std::vector<std::filesystem::path> objects{linker_opts.objects.begin(),
                                               linker_opts.objects.end()};
    std::ranges::copy(opts_.later_libraries, std::back_inserter(objects));
    linker_opts.objects = objects;
    const auto chosen{codegen::choose_c_library(opts_.target_opts, linker_opts)};
    if (!chosen) { return report_codegen_error(error_stream_, chosen.error()); }
    if (!chosen->linked && chosen->reason) {
        clap::warning(
            error_stream_,
            fmt::format("--c-runtime none leaves the C library out, though {}", *chosen->reason));
    }
    ctx_.link_libc = chosen->linked;
    link_libc_     = chosen->linked;
    return {};
}

auto compilation::settle_source_libraries(gsl::span<const sema::astgen::lowered_module> lowered)
    -> stdx::result<bool, clap::error> {
    if (link_libc_.value_or(false)) { return false; }
    auto libraries{opts_.libraries};
    for (const auto& item : lowered) {
        const auto& uir{item.result.uir};
        for (const auto& decl : uir.decls()) {
            if (decl.extern_target.len == 0) { continue; }
            std::string named{uir.string(decl.extern_target)};
            // `extern("c")` names the target's default ABI, not a library to link
            if (named != "c" && !std::ranges::contains(libraries, named)) {
                libraries.emplace_back(std::move(named));
            }
        }
    }
    if (libraries.size() == opts_.libraries.size()) { return false; }

    auto linker_opts{linker_options()};
    linker_opts.libraries = libraries;
    const auto chosen{codegen::choose_c_library(opts_.target_opts, linker_opts)};
    if (!chosen) { return report_codegen_error(error_stream_, chosen.error()); }
    if (!chosen->linked) { return false; }
    ctx_.link_libc = true;
    link_libc_     = true;
    return true;
}

auto compilation::compile_c(const std::filesystem::path& source)
    -> stdx::result<std::filesystem::path, clap::error> {
    // Clang's levels, by what ghoti's own code is optimized for
    const auto level{[&] -> std::string_view {
        switch (opts_.opt_opts.level) {
        case target::opt_level::O0: return "0";
        case target::opt_level::O1: return "1";
        case target::opt_level::O3: return "3";
        case target::opt_level::Os: return "s";
        case target::opt_level::Oz: return "z";
        default:                    return "2";
        }
    }()};
    // Clang makes its own target machine, from the targets registered here
    codegen::initialize_all_targets();
    auto object{c_headers_.compiled(
        source,
        {.level = std::string{level}, .bitcode = opts_.lto, .debug_info = opts_.debug_info})};
    if (!object) {
        return clap::fatal(error_stream_,
                           object.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                           clap::error::C_SOURCE_FAILED);
    }
    return std::move(*object);
}

auto compilation::link_inputs()
    -> stdx::result<gsl::span<const std::filesystem::path>, clap::error> {
    TRY(prepare_link_inputs());
    return gsl::span<const std::filesystem::path>{*link_inputs_};
}

auto compilation::build_without_source(codegen::output_type type)
    -> stdx::result<void, clap::error> {
    TRY(ensure_output_directory());
    const auto others{opts_.other_inputs()};

    // The one LLVM IR input is shown as the build compiles it
    const auto dump{[&](const stdx::option<std::filesystem::path>& path,
                        codegen::foreign_dump what) -> stdx::result<void, clap::error> {
        if (!path) { return {}; }
        auto text{codegen::foreign_input_dump(
            others.front().path, opts_.target_opts, opts_.opt_opts, what)};
        if (!text) { return report_codegen_error(error_stream_, text.error()); }
        std::ofstream out{*path, std::ios::binary | std::ios::trunc};
        fmt::print(out, "{}", *text);
        if (!out) {
            return clap::fatal(error_stream_,
                               fmt::format("could not write to '{}'", path_utils::display(*path)),
                               clap::error::IO_ERROR);
        }
        return {};
    }};
    TRY(dump(opts_.emit_llvm_ir_path, codegen::foreign_dump::LLVM_IR));
    TRY(dump(opts_.emit_llvm_bc_path, codegen::foreign_dump::LLVM_BITCODE));
    TRY(dump(opts_.emit_asm_path, codegen::foreign_dump::ASSEMBLY));

    // One input that is compiled is the object, with nothing to merge it with
    if (type == codegen::output_type::OBJECT && others.size() == 1) {
        const auto& input{others.front()};
        if (!path_utils::is_file(input.path)) {
            return clap::fatal(error_stream_,
                               fmt::format("file '{}' not found", input.path.string()),
                               clap::error::FILE_NOT_FOUND);
        }
        if (input.kind == codegen::input_kind::C_SOURCE) {
            const auto      object{TRY(compile_c(input.path))};
            std::error_code ec;
            std::filesystem::copy_file(
                object, opts_.output_path, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                return clap::fatal(
                    error_stream_,
                    fmt::format("could not write to '{}'", path_utils::display(opts_.output_path)),
                    clap::error::IO_ERROR);
            }
            return {};
        }
        auto built{codegen::compile_foreign_input(
            input.path, input.kind, opts_.target_opts, opts_.opt_opts, opts_.output_path)};
        if (!built) { return report_codegen_error(error_stream_, built.error()); }
        return {};
    }

    TRY(prepare_link_inputs());
    auto linker_opts{linker_options()};
    linker_opts.objects = {};
    auto linked{codegen::link_objects(
        *link_inputs_, opts_.output_path, type, opts_.target_opts, linker_opts)};
    if (!linked) { return report_codegen_error(error_stream_, linked.error()); }
    return {};
}

auto compilation::linker_options() -> codegen::extra_linker_options {
    codegen::extra_linker_options linker_opts{
        .objects       = link_inputs_ ? gsl::span{*link_inputs_} : gsl::span{opts_.extra_objects},
        .library_paths = opts_.library_paths,
        .libraries     = opts_.libraries,
    };
    linker_opts.strip = opts_.strip;
    linker_opts.lto   = opts_.lto;
    // A debug file beside an image deleted after it runs would be left behind
    linker_opts.debug_info = opts_.debug_info && opts_.keeps_output;
    linker_opts.runtime    = opts_.c_runtime;
    linker_opts.link_libc  = link_libc_;
    linker_opts.mingw_dir  = opts_.mingw_dir;
    linker_opts.libc_dir   = opts_.libc_dir;
    linker_opts.stack_size = opts_.stack_size;
    linker_opts.c_objects  = c_objects_;
    if (opts_.compiler_rt) { linker_opts.compiler_rt.emplace(runtime::make_compiler_rt_options()); }
    return linker_opts;
}

auto compilation::validate_input_path() -> stdx::result<void, clap::error> {
    if (!path_utils::exists(opts_.input_path)) {
        return clap::fatal(error_stream_,
                           fmt::format("file '{}' not found", opts_.input_path.string()),
                           clap::error::FILE_NOT_FOUND);
    }
    if (!std::filesystem::is_regular_file(opts_.input_path)) {
        return clap::fatal(
            error_stream_,
            fmt::format("input path '{}' is not a regular file", opts_.input_path.string()),
            clap::error::FILE_NOT_FOUND);
    }

    if (auto rel{path_utils::make_relative(opts_.input_path)}) {
        opts_.input_path = std::move(*rel);
    }
    return {};
}

auto compilation::ensure_output_directory() -> stdx::result<void, clap::error> {
    TRY(ensure_directory(opts_.output_path.parent_path()));
    // A dump goes to `ghoti-out` too, which even `analyze` may be the first to need
    for (const auto* emitted : {&opts_.emit_gir_path,
                                &opts_.emit_uir_path,
                                &opts_.emit_llvm_ir_path,
                                &opts_.emit_llvm_bc_path,
                                &opts_.emit_asm_path,
                                &opts_.emit_h_path}) {
        if (*emitted) { TRY(ensure_directory((*emitted)->parent_path())); }
    }
    return {};
}

auto compilation::ensure_directory(const std::filesystem::path& parent)
    -> stdx::result<void, clap::error> {
    if (parent.empty()) { return {}; }
    std::error_code ec;
    if (std::filesystem::is_directory(parent, ec)) { return {}; }
    if (path_utils::exists(parent)) {
        return clap::fatal(error_stream_,
                           fmt::format("output location '{}' is not a directory", parent.string()),
                           clap::error::IO_ERROR);
    }
    if (!std::filesystem::create_directories(parent, ec) || ec) {
        return clap::fatal(error_stream_,
                           fmt::format("could not create output directory '{}': {}",
                                       parent.string(),
                                       ec.message()),
                           clap::error::IO_ERROR);
    }
    return {};
}

auto compilation::setup_module_manager() -> stdx::result<void, clap::error> {
    if (const auto checked{mod::check_overrides()}; !checked) {
        return clap::fatal(error_stream_, checked.error(), clap::error::COMPILATION_FAILED);
    }

    if (opts_.recover_syntax) { manager_.enable_syntax_recovery(); }
    if (const auto stdlib_path{mod::find_stdlib()}) {
        if (auto res{manager_.add_library_module("std", *stdlib_path)}; !res) {
            return clap::fatal(error_stream_,
                               fmt::format("failed to register stdlib: {}",
                                           res.error().get_message().value_or(GHOTI_UNKNOWN_ERROR)),
                               clap::error::COMPILATION_FAILED);
        }
    } else {
        return clap::fatal(
            error_stream_,
            fmt::format("could not locate the ghoti standard library; set {} to its mod.gh "
                        "path, or run from within a source checkout",
                        GHOTI_STDLIB_ENV),
            clap::error::COMPILATION_FAILED);
    }

    for (const auto& mod : opts_.modules) {
        if (!path_utils::exists(mod.path)) {
            return clap::fatal(
                error_stream_,
                fmt::format("module '{}' root path '{}' not found", mod.name, mod.path.string()),
                clap::error::FILE_NOT_FOUND);
        }

        if (auto res{manager_.add_library_module(mod.name, mod.path)}; !res) {
            return clap::fatal(error_stream_,
                               fmt::format("failed to register module '{}': {}",
                                           mod.name,
                                           res.error().get_message().value_or(GHOTI_UNKNOWN_ERROR)),
                               clap::error::COMPILATION_FAILED);
        }
    }
    return {};
}

auto report_codegen_error(std::ostream& error_stream, const codegen::diagnostic& diag)
    -> stdx::err<clap::error> {
    return clap::fatal(error_stream,
                       diag.get_message().value_or(GHOTI_UNKNOWN_ERROR),
                       clap::error::COMPILATION_FAILED);
}

auto run_built_executable(const options& opts, std::ostream& error_stream, bool cleanup_output)
    -> stdx::result<void, clap::error> {
    std::vector<std::string> child_argv{opts.output_path.string()};
    child_argv.insert(child_argv.end(), opts.forwarded_args.begin(), opts.forwarded_args.end());

    stdx::option<tempfile> built_exe;
    if (cleanup_output) { built_exe.emplace(std::in_place, opts.output_path); }

    // The program (or test suite) owns its runtime; never impose the default spawn timeout on it.
    const auto exit_code_opt{
        spawn_child(mock_argv{std::move(child_argv)}, std::chrono::milliseconds::max())};
    if (!exit_code_opt) {
        return clap::fatal(error_stream,
                           fmt::format("failed to execute '{}'", opts.output_path.string()),
                           clap::error::UNEXPECTED_ERROR);
    }

    if (const auto exit_code{*exit_code_opt}; exit_code != 0) {
        return stdx::err{static_cast<clap::error>(exit_code)};
    }
    return {};
}

auto add_cpu_options(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--cpu",
                     opts.cpu,
                     "Target CPU: `generic` (the default), `native` for this machine, or a model "
                     "such as `skylake` or `apple-m1`")
        ->default_val(opts.cpu);
    subcmd->add_option(
        "--features", opts.features, "Target CPU features to add or remove: `+avx2,-sse4.2`");
}

auto add_c_header_options(gsl::not_null<CLI::App*> subcmd, c_header_options& opts) -> void {
    subcmd->add_option("-I", opts.include_dirs, "Add a directory to the C include search");
    subcmd->add_option(
        "--isystem", opts.system_include_dirs, "Add a directory to the C system include search");
    subcmd->add_option("-D", opts.defines, "Define a C macro, as 'name' or 'name=value'");
    subcmd->add_option("-U", opts.undefines, "Undefine a C macro");
    subcmd->add_option("--std", opts.standard, "The C standard imported headers are read as")
        ->capture_default_str();
    subcmd->add_flag("--no-system-includes",
                     opts.no_system_includes,
                     "Leave this machine's C library and SDK headers out of the search");
    subcmd
        ->add_option(
            "--c-flag", opts.flags, "Hand clang an argument as written when it compiles a C source")
        ->allow_extra_args(false)
        ->multi_option_policy(CLI::MultiOptionPolicy::TakeAll);
}

auto add_cache_dir_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--cache-dir",
                     opts.cache_dir,
                     "Keep what the build derives from the project here, not in '.ghoti-cache'")
        ->type_name("DIR");
}

auto setup_analysis_flags(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd->add_option(
        "-m,--module", opts.module_raw_args, "Register a library module (format: <name>,<path>)");
    subcmd->add_option("--target", opts.target, "Target triple");
    add_cpu_options(subcmd, opts);
    add_mode_option(subcmd, opts);
    add_policy_options(subcmd, opts);
    add_error_limit_option(subcmd, opts);
    add_out_dir_option(subcmd, opts);
    add_emit_flag(subcmd, opts.emit_gir_path, "--emit-gir", "Write the GIR dump", ".gir");
    add_emit_flag(subcmd,
                  opts.emit_uir_path,
                  "--emit-uir",
                  "Write the UIR every module of the program lowers to",
                  ".uir");
    add_emit_flag(subcmd,
                  opts.emit_h_path,
                  "--emit-h",
                  "Write a C header declaring the program's exports",
                  ".h");
    add_c_header_options(subcmd, opts.c_headers);
    add_cache_dir_option(subcmd, opts);
    add_feature_option(subcmd, opts);
    // Code is compiled for the C runtime its link brings, whether or not this command links it
    add_c_runtime_options(subcmd, opts);
    subcmd->add_flag("--check-all",
                     opts.check_all,
                     "Analyze every declaration, not only what main, exports and tests reach");
}

auto setup_flags(gsl::not_null<CLI::App*>       subcmd,
                 raw_options&                   opts,
                 stdx::option<std::string_view> output_desc) -> void {
    if (output_desc) { subcmd->add_option("-o,--output", opts.output, std::string{*output_desc}); }
    setup_analysis_flags(subcmd, opts);
    subcmd->add_option("--object",
                       opts.extra_objects,
                       "Link an object file or archive, or an assembly (.s) or LLVM IR "
                       "(.ll / .bc) file compiled first");
    add_input_kind_options(subcmd, opts);
    subcmd->add_option(
        "-L,--library-path", opts.library_paths, "Add directory to library search paths");
    subcmd->add_option("-l,--library", opts.libraries, "Link against library name");
    subcmd
        ->add_flag("--debug-passes",
                   opts.debug_passes,
                   "Enable debug logging and IR printing after passes")
        ->default_val(opts.debug_passes);
    subcmd->add_flag("--time-passes", opts.time_passes, "Enable pass execution timing report")
        ->default_val(opts.time_passes);
    subcmd
        ->add_option("--codegen-units",
                     opts.codegen_units,
                     "Emit an executable's code as up to N objects at once (0: as many as help in "
                     "a debug build, one in an optimized build)")
        ->type_name("N")
        ->default_val(opts.codegen_units);
    add_emit_flag(subcmd, opts.emit_llvm_ir_path, "--emit-llvm-ir", "Write the LLVM IR", ".ll");
    add_emit_flag(
        subcmd, opts.emit_llvm_bc_path, "--emit-llvm-bc", "Write the LLVM bitcode", ".bc");
    add_emit_flag(subcmd, opts.emit_asm_path, "--emit-asm", "Write the native assembly", ".s");
}

auto add_out_dir_option(gsl::not_null<CLI::App*> subcmd, raw_options& opts) -> void {
    subcmd
        ->add_option("--out-dir",
                     opts.out_dir,
                     fmt::format("Write the output, when -o doesn't name it, and the --emit-* "
                                 "files given no FILE to DIR (default: {})",
                                 DEFAULT_OUTPUT_DIR))
        ->type_name("DIR");
}

auto add_emit_flag(gsl::not_null<CLI::App*>   subcmd,
                   stdx::option<std::string>& path,
                   std::string_view           name,
                   std::string_view           what,
                   std::string_view           extension) -> void {
    subcmd
        ->add_flag(fmt::format("{}{{}}", name),
                   path,
                   fmt::format("{} beside the program, as <program>{}, or to FILE with {}=FILE",
                               what,
                               extension,
                               name))
        ->option_text("[=FILE]");
}

auto options::emit_debug_artifacts(codegen::backend&       backend,
                                   gir::module_t&          gir_mod,
                                   std::ostream&           error_stream,
                                   codegen::build_artifact artifact) const
    -> stdx::result<void, clap::error> {
    const auto write_file{[&](const std::filesystem::path& path,
                              std::string_view             contents,
                              std::string_view label) -> stdx::result<void, clap::error> {
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        if (!out) {
            return clap::fatal(error_stream,
                               fmt::format("could not open '{}' to write {}", path.string(), label),
                               clap::error::IO_ERROR);
        }
        fmt::print(out, "{}", contents);
        if (!out) {
            return clap::fatal(error_stream,
                               fmt::format("failed to write {} to '{}'", label, path.string()),
                               clap::error::IO_ERROR);
        }
        return {};
    }};

    if (emit_gir_path) { TRY(write_file(*emit_gir_path, gir_mod.to_string(), "GIR")); }

    if (emit_llvm_ir_path) {
        auto ir{backend.emit_llvm_ir_text(gir_mod, target_opts, opt_opts, artifact)};
        if (!ir) {
            return clap::fatal(error_stream,
                               ir.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                               clap::error::COMPILATION_FAILED);
        }
        TRY(write_file(*emit_llvm_ir_path, *ir, "LLVM IR"));
    }

    if (emit_llvm_bc_path) {
        auto bitcode{backend.emit_llvm_bc(gir_mod, target_opts, opt_opts, artifact)};
        if (!bitcode) {
            return clap::fatal(error_stream,
                               bitcode.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                               clap::error::COMPILATION_FAILED);
        }
        TRY(write_file(*emit_llvm_bc_path, *bitcode, "LLVM bitcode"));
    }

    if (emit_asm_path) {
        auto asm_text{backend.emit_asm_text(gir_mod, target_opts, opt_opts, artifact)};
        if (!asm_text) {
            return clap::fatal(error_stream,
                               asm_text.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                               clap::error::COMPILATION_FAILED);
        }
        TRY(write_file(*emit_asm_path, *asm_text, "assembly"));
    }

    return {};
}

} // namespace ghoti::cmd::build
