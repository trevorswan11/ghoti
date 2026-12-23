#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/ostream.h>
#include <gsl/util>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/options.hh"
#include "support/bin_utils.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("build_exe command execution") {
    SECTION("Non-existent input file returns FILE_NOT_FOUND") {
        const codegen::llvm_scope scope;
        cmd::build_exe            cmd{{
            .input_path  = "non_existent_file_12345.gh",
            .output_path = "out_exe",
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("Valid source file with pub main compiles and emits executable file") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_exe_source.gh"};
        const tempfile            exe_file{"test_exe_output"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(args: [][:0]u8): void {{
                    return;
                }};
            )");
        }

        const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                     .level      = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
    }

    SECTION("An executable is built through the entry code") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_exe_uir.gh"};
        const tempfile            exe_file{"test_exe_uir_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                const fib = fn(n: i32): i32 {{ return if (n < 2) n else fib(n - 1) + fib(n - 2); }};
                pub const main = fn(): i32 {{ return fib(10); }};
            )");
        }

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
    }

    SECTION("Valid main returning i32 directly with @as(i32, args.len) compiles and emits "
            "executable file") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_exe_as_cast.gh"};
        const tempfile            exe_file{"test_exe_as_cast_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(args: [][:0]u8): i32 {{
                    return @intCast(i32, args.len);
                }};
            )");
        }

        const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                     .level      = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
    }

    SECTION("Valid parameterless main function compiles and links executable") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_no_args_main.gh"};
        const tempfile            exe_file{"test_no_args_main_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(): i32 {{
                    return 42;
                }};
            )");
        }

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
            .target_opts =
                {
                    .triple_str = "x86_64-unknown-linux-gnu",
                    .level      = target::opt_level::O2,
                },
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
    }

    SECTION("Cross-target executable compilation for Linux x86_64 emits ELF binary") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_linux_exe_source.gh"};
        const tempfile            exe_file{"test_linux_exe_output"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(args: [][:0]u8): void {{
                    return;
                }};
            )");
        }

        const target::target_options target_opts{
            .triple_str = "x86_64-unknown-linux-gnu",
            .level      = target::opt_level::O2,
        };
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
        CHECK(bin_utils::check_elf_header(exe_file));
    }

    SECTION("Private main function (not pub) returns COMPILATION_FAILED") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_private_main.gh"};
        const tempfile            exe_file{"test_private_main_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                const main = fn(args: [][:0]u8): void {{
                    return;
                }};
            )");
        }

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("Invalid main signature returns COMPILATION_FAILED") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_invalid_main.gh"};
        const tempfile            exe_file{"test_invalid_main_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(): bool {{
                    return true;
                }};
            )");
        }

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("Syntax error in a non-first top-level declaration returns COMPILATION_FAILED") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_syntax_error_after_decl.gh"};
        const tempfile            exe_file{"test_syntax_error_after_decl_out"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                const X = 1;

                pub const main = fn(): i32 {{
                    return 1 +;
                }};
            )");
        }

        cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("build_exe with extra precompiled objects, library search paths, and library flags") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_exe_extra_opts.gh"};
        const tempfile            exe_file{"test_exe_extra_opts_output"};
        tempfile                  extra_obj{"test_extra_helper.o"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(args: [][:0]u8): void {{
                    return;
                }};
            )");
        }

        // Create a dummy extra object file
        {
            std::ofstream out{extra_obj.path};
            fmt::print(out, "dummy object content");
        }

        const cmd::build_exe cmd{{
            .input_path  = src_file,
            .output_path = exe_file,
            .target_opts =
                {
                    .triple_str = "x86_64-unknown-linux-gnu",
                    .level      = target::opt_level::O2,
                },
            .opt_opts      = {.level = target::opt_level::O2},
            .extra_objects = {extra_obj},
            .library_paths = {std::filesystem::path{"/usr/lib"}, std::filesystem::path{"/lib"}},
            .libraries     = {"m", "c"},
        }};
        CHECK(cmd.get_opts().extra_objects.size() == 1);
        CHECK(cmd.get_opts().library_paths.size() == 2);
        CHECK(cmd.get_opts().libraries.size() == 2);
    }
}

TEST_CASE("build_exe analyzes only what main reaches unless --check-all is given") {
    const codegen::llvm_scope scope;
    const tempfile            src_file{"test_exe_lazy.gh"};
    const tempfile            exe_file{"test_exe_lazy_out"};

    {
        std::ofstream out{src_file.path};
        fmt::print(out, R"(
            const _unused = fn(): i32 {{ return true; }};
            pub const main = fn(): i32 {{ return 0; }};
        )");
    }

    SECTION("An unused declaration's error doesn't stop the build") {
        std::ostringstream errors;
        cmd::build_exe     cmd{{.input_path = src_file, .output_path = exe_file}, errors};
        REQUIRE(cmd.execute());
        CHECK(errors.view().empty());
    }

    SECTION("--check-all reports it") {
        std::ostringstream errors;
        cmd::build_exe     cmd{{.input_path = src_file, .output_path = exe_file, .check_all = true},
                               errors};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(errors.view().contains("TYPE_MISMATCH"));
    }
}

TEST_CASE("build_exe reports an error in what main reaches") {
    const codegen::llvm_scope scope;
    const tempfile            src_file{"test_exe_lazy_used.gh"};
    const tempfile            exe_file{"test_exe_lazy_used_out"};

    {
        std::ofstream out{src_file.path};
        fmt::print(out, R"(
            const helper = fn(): i32 {{ return true; }};
            const middle = fn(): i32 {{ return helper(); }};
            pub const main = fn(): i32 {{ return middle(); }};
        )");
    }

    std::ostringstream errors;
    cmd::build_exe     cmd{{.input_path = src_file, .output_path = exe_file}, errors};
    CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    CHECK(errors.view().contains("TYPE_MISMATCH"));
}

TEST_CASE("build_exe reports an error in the start module rather than failing silently") {
    const codegen::llvm_scope scope;
    const tempfile            src_file{"test_exe_bad_start.gh"};
    const tempfile            start_file{"test_exe_bad_start_entry.gh"};
    const tempfile            exe_file{"test_exe_bad_start_out"};
    {
        std::ofstream out{src_file.path};
        fmt::print(out, "pub const main = fn(): i32 {{ return 0; }};\n");
    }
    {
        std::ofstream out{start_file.path};
        fmt::print(out, "const entry = fn(): i32 {{ return not_declared_anywhere; }};\n");
    }

    const std::string previous{get_env("GHOTI_START").value_or("")};
    const auto        restore{gsl::finally([&] { set_env("GHOTI_START", previous); })};
    set_env("GHOTI_START", start_file.path.string());

    std::ostringstream errors;
    cmd::build_exe     cmd{{.input_path = src_file, .output_path = exe_file}, errors};
    CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    CHECK(errors.view().contains("not_declared_anywhere"));
}

} // namespace ghoti::tests
