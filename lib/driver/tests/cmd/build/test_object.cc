#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/ostream.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/options.hh"
#include "support/bin_utils.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("build_obj command execution") {
    SECTION("Non-existent input file returns FILE_NOT_FOUND") {
        const codegen::llvm_scope scope;
        cmd::build_obj            cmd{{
            .input_path  = "non_existent_file_12345.gh",
            .output_path = "out.o",
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("Valid source file compiles and emits object file") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_source.gh"};
        const tempfile            obj_file{"test_output.o"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const add = fn(a: i64, b: i64): i64 {{
                    return a + b;
                }};

                pub const main = fn(): i64 {{
                    return add(40, 2);
                }};
            )");
        }

        const target::target_options     target_opts{.level = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_obj cmd{{
            .input_path  = src_file,
            .output_path = obj_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
    }

    SECTION("Cross-target compilation for Linux x86_64 emits ELF binary") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_linux_source.gh"};
        const tempfile            obj_file{"test_linux_output.o"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const square = fn(x: i64): i64 {{
                    return x * x;
                }};
            )");
        }

        const target::target_options target_opts{
            .triple_str = "x86_64-unknown-linux-gnu",
            .level      = target::opt_level::O2,
        };
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        cmd::build_obj cmd{{
            .input_path  = src_file,
            .output_path = obj_file,
            .target_opts = target_opts,
            .opt_opts    = opt_opts,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
        CHECK(bin_utils::check_elf_header(obj_file));
    }

    SECTION("Invalid syntax returns COMPILATION_FAILED") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_invalid.gh"};
        const tempfile            obj_file{"test_invalid.o"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, "pub const invalid_syntax = ;;;");
        }

        cmd::build_obj cmd{{.input_path = src_file, .output_path = obj_file}};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("Multi-file compilation with relative file import on disk") {
        const codegen::llvm_scope scope;
        // Place helper in the same directory as main
        const auto     parent_dir{std::filesystem::temp_directory_path()};
        const tempfile helper_path{std::in_place, parent_dir / "ghoti_test_helper.gh"};
        const tempfile main_path{std::in_place, parent_dir / "ghoti_test_main.gh"};

        const tempfile obj_file{"test_multi_out.o"};
        {
            std::ofstream helper_out{helper_path.path};
            fmt::print(helper_out, R"(
                pub const multiply = fn(a: i64, b: i64): i64 {{
                    return a * b;
                }};
            )");

            std::ofstream main_out{main_path.path};
            fmt::print(main_out, R"(
                pub import "ghoti_test_helper.gh" as helper;

                pub const calc = fn(x: i64): i64 {{
                    return helper.multiply(x, 2);
                }};
            )");
        }

        cmd::build_obj cmd{{.input_path = main_path, .output_path = obj_file}};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
    }

    SECTION("Standard library import on disk with generic functions") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_std_import.gh"};
        const tempfile            obj_file{"test_std_output.o"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub import std;

                pub const ver = fn(): auto {{
                    return std.VERSION;
                }};
            )");
        }

        cmd::build_obj cmd{{.input_path = src_file, .output_path = obj_file}};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
    }

    SECTION("Custom library module import via -m on disk") {
        const codegen::llvm_scope scope;
        tempfile                  custom_lib{"test_custom_lib.gh"};
        const tempfile            src_file{"test_custom_import.gh"};
        const tempfile            obj_file{"test_custom_output.o"};

        {
            std::ofstream lib_out{custom_lib.path};
            fmt::print(lib_out, R"(
                pub const custom_fn = fn(x: i64): i64 {{
                    return x + 100;
                }};
            )");

            std::ofstream src_out{src_file.path};
            fmt::print(src_out, R"(
                pub import mylib;

                pub const run_custom = fn(v: i64): i64 {{
                    return mylib.custom_fn(v);
                }};
            )");
        }

        std::vector<cmd::build::module_binding> modules{{"mylib", custom_lib}};
        cmd::build_obj                          cmd{{
            .input_path  = src_file,
            .output_path = obj_file,
            .modules     = std::move(modules),
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
    }

    SECTION("A syntax error inside a -m library module fails cleanly instead of crashing "
            "codegen") {
        const codegen::llvm_scope scope;
        tempfile                  broken_lib{"test_broken_lib.gh"};
        const tempfile            src_file{"test_broken_lib_import.gh"};
        const tempfile            obj_file{"test_broken_lib_output.o"};

        {
            std::ofstream lib_out{broken_lib.path};
            fmt::print(lib_out, R"(
                pub const custom_fn = fn(x: i64): i64 {{
                    return x + 100l;
                }};
            )");

            std::ofstream src_out{src_file.path};
            fmt::print(src_out, R"(
                pub import mylib;

                pub const run_custom = fn(v: i64): i64 {{
                    return mylib.custom_fn(v);
                }};
            )");
        }

        std::vector<cmd::build::module_binding> modules{{"mylib", broken_lib}};
        cmd::build_obj                          cmd{{
            .input_path  = src_file,
            .output_path = obj_file,
            .modules     = std::move(modules),
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK_FALSE(path_utils::exists(obj_file));
    }

    SECTION("Custom generic library module import via -m on disk") {
        const codegen::llvm_scope scope;
        tempfile                  custom_lib{"test_custom_generic_lib.gh"};
        const tempfile            src_file{"test_custom_generic_import.gh"};
        const tempfile            obj_file{"test_custom_generic_output.o"};

        {
            std::ofstream lib_out{custom_lib.path};
            fmt::print(lib_out, R"(
                pub const clamp = fn(val: auto, low: auto, high: auto): auto {{
                    if (val < low) {{
                        return low;
                    }}
                    if (val > high) {{
                        return high;
                    }}
                    return val;
                }};
            )");

            std::ofstream src_out{src_file.path};
            fmt::print(src_out, R"(
                pub import math;

                pub const clamp_int = fn(v: i64): i64 {{
                    return math.clamp(v, 0, 100);
                }};
            )");
        }

        std::vector<cmd::build::module_binding> modules{{"math", custom_lib}};
        cmd::build_obj                          cmd{{
            .input_path  = src_file,
            .output_path = obj_file,
            .modules     = std::move(modules),
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(obj_file));
        CHECK(std::filesystem::file_size(obj_file) > 0);
    }

    SECTION("--emit-gir / --emit-llvm-ir / --emit-llvm-bc / --emit-asm write the requested dumps") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_emit_src.gh"};
        const tempfile            obj_file{"test_emit_out.o"};
        tempfile                  gir_file{"test_emit_out.gir"};
        tempfile                  ir_file{"test_emit_out.ll"};
        tempfile                  bc_file{"test_emit_out.bc"};
        tempfile                  asm_file{"test_emit_out.s"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const add = fn(a: i64, b: i64) callconv(.c): i64 {{
                    return a + b;
                }};
                @export(add, .{{ .name = "add" }});
            )");
        }

        cmd::build_obj cmd{{
            .input_path        = src_file,
            .output_path       = obj_file,
            .emit_gir_path     = gir_file,
            .emit_llvm_ir_path = ir_file,
            .emit_llvm_bc_path = bc_file,
            .emit_asm_path     = asm_file,
        }};
        REQUIRE(cmd.execute());

        const auto slurp{[](const std::filesystem::path& p) -> std::string {
            const std::ifstream in{p, std::ios::binary};
            std::stringstream   ss;
            ss << in.rdbuf();
            return ss.str();
        }};

        REQUIRE(path_utils::exists(gir_file.path));
        const auto gir_text{slurp(gir_file.path)};
        CHECK(gir_text.contains("fn add("));
        CHECK(gir_text.ends_with('\n'));
        CHECK_FALSE(gir_text.ends_with("\n\n"));

        REQUIRE(path_utils::exists(ir_file.path));
        const auto ir{slurp(ir_file.path)};
        CHECK(ir.contains("define"));
        CHECK(ir.contains("@add"));

        // Raw bitcode, or the wrapper Darwin puts around it
        REQUIRE(path_utils::exists(bc_file.path));
        const auto bitcode{slurp(bc_file.path)};
        CHECK((bitcode.starts_with("BC\xC0\xDE") || bitcode.starts_with("\xDE\xC0\x17\x0B")));

        REQUIRE(path_utils::exists(asm_file));
        const auto asm_text{slurp(asm_file)};
        CHECK_FALSE(asm_text.empty());
        CHECK(asm_text.contains("add"));
    }
}

TEST_CASE("build_obj follows an import written as an absolute path") {
    const codegen::llvm_scope scope;
    const tempfile            helper{"test_abs_import_helper.gh"};
    const tempfile            src_file{"test_abs_import_main.gh"};
    const tempfile            obj_file{"test_abs_import_out.o"};
    {
        std::ofstream helper_out{helper.path};
        fmt::print(helper_out, "pub const seven = fn(): i64 {{ return 7; }};\n");
        // A generic string keeps Windows separators from being read as escapes
        std::ofstream src_out{src_file.path};
        fmt::print(src_out,
                   "import \"{}\" as h;\npub const get = fn(): i64 {{ return h.seven(); }};\n",
                   std::filesystem::absolute(helper.path).generic_string());
    }

    cmd::build_obj cmd{{.input_path = src_file, .output_path = obj_file}};
    REQUIRE(cmd.execute());
    CHECK(path_utils::exists(obj_file));
}

TEST_CASE("build_obj reports an assembler error in inline asm instead of exiting") {
    const codegen::llvm_scope scope;
    const tempfile            src_file{"test_bad_asm_src.gh"};
    const tempfile            obj_file{"test_bad_asm_out.o"};
    {
        std::ofstream out{src_file.path};
        fmt::print(out, R"(
            const f = fn() callconv(.c): void {{
                asm {{ template: "definitely_not_an_instruction", options: (volatile) }};
            }};
            @export(f, .{{ .name = "f" }});
        )");
    }

    const target::target_options target_opts{.triple_str = "x86_64-unknown-linux-gnu"};
    cmd::build_obj               cmd{
        {.input_path = src_file, .output_path = obj_file, .target_opts = target_opts}};
    CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
}

TEST_CASE("build_obj creates a missing output directory") {
    const codegen::llvm_scope scope;
    const tempfile            src_file{"test_nested_out_src.gh"};
    {
        std::ofstream out{src_file.path};
        fmt::print(out, "pub const one = fn(): i32 {{ return 1; }};\n");
    }

    const auto     out_dir{std::filesystem::path{tempfile::make_temp_path("ghoti_nested_out")}};
    const auto     obj_path{out_dir / "deeper" / "out.o"};
    cmd::build_obj cmd{{.input_path = src_file, .output_path = obj_path}};
    REQUIRE(cmd.execute());
    CHECK(path_utils::exists(obj_path));

    std::error_code ec;
    std::filesystem::remove_all(out_dir, ec);
}

} // namespace ghoti::tests
