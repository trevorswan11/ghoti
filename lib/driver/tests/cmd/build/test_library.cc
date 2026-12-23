#include <filesystem>
#include <fstream>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/ostream.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("build_lib command execution") {
    SECTION("Non-existent input file returns FILE_NOT_FOUND") {
        const codegen::llvm_scope scope;
        cmd::build_lib            cmd{{
            .input_path  = "non_existent_file_12345.gh",
            .output_path = "out.a",
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("Valid source file compiles and emits static library file") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_lib_source.gh"};
        const tempfile            lib_file{"test_output.a"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const add = fn(a: i64, b: i64): i64 {{
                    return a + b;
                }};
            )");
        }

        const target::target_options     target_opts{.level = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_lib cmd{{
            .input_path  = src_file,
            .output_path = lib_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(lib_file));
        CHECK(std::filesystem::file_size(lib_file) > 0);
    }

    SECTION("Cross-target compilation for Linux x86_64 emits static library") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_linux_lib_source.gh"};
        const tempfile            lib_file{"test_linux_output.a"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const mul = fn(x: i64, y: i64): i64 {{
                    return x * y;
                }};
            )");
        }

        const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                     .level      = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_lib cmd{{
            .input_path  = src_file,
            .output_path = lib_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(lib_file));
        CHECK(std::filesystem::file_size(lib_file) > 0);
    }

    SECTION("Cross-target compilation for Linux x86_64 emits dynamic library (.so)") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_linux_dylib_source.gh"};
        const tempfile            lib_file{"test_linux_output.so"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const mul = fn(x: i64, y: i64): i64 {{
                    return x * y;
                }};
            )");
        }

        const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                     .level      = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_lib cmd{{
            .input_path  = src_file,
            .output_path = lib_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
            .dynamic     = true,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(lib_file));
        CHECK(std::filesystem::file_size(lib_file) > 0);
    }

    SECTION("Host-target dynamic library with a `main` symbol links with no CRT entry point") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_host_dylib_source.gh"};
        const tempfile            lib_file{"test_host_dylib_output.dll"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(): i32 {{
                    return 3;
                }};
            )");
        }

        cmd::build_lib cmd{{
            .input_path  = src_file,
            .output_path = lib_file,
            .dynamic     = true,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(lib_file));
    }

    SECTION("Directory input path reports FILE_NOT_FOUND instead of failing silently") {
        const codegen::llvm_scope scope;
        cmd::build_lib            cmd{{
            .input_path  = std::filesystem::temp_directory_path(),
            .output_path = "out.a",
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("Building static library and linking into executable") {
        const codegen::llvm_scope scope;
        const tempfile            lib_src{"math_lib.gh"};
        tempfile                  lib_file{"libmath.a"};
        const tempfile            exe_src{"app_main.gh"};
        const tempfile            exe_file{"app_main"};

        {
            std::ofstream out{lib_src.path};
            fmt::print(out, R"(
                pub const compute = fn(x: i64): i64 {{
                    return x + 100;
                }};
            )");
        }

        {
            std::ofstream out{exe_src.path};
            fmt::print(out, R"(
                pub const main = fn(args: [][:0]u8): void {{
                    return;
                }};
            )");
        }

        const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                     .level      = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        // 1. Build static library
        cmd::build_lib lib_cmd{{
            .input_path  = lib_src,
            .output_path = lib_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(lib_cmd.execute());
        REQUIRE(path_utils::exists(lib_file));

        // 2. Build executable linking against the static library via extra_objects
        cmd::build_exe exe_cmd{{
            .input_path    = exe_src,
            .output_path   = exe_file,
            .target_opts   = target_opts,
            .opt_opts      = opt_opts,
            .extra_objects = {lib_file},
        }};
        REQUIRE(exe_cmd.execute());
        CHECK(path_utils::exists(exe_file));
        CHECK(std::filesystem::file_size(exe_file) > 0);
    }
}

} // namespace ghoti::tests
