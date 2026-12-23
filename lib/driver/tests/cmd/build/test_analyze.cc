#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/ostream.h>
#include <gsl/util>

#include "driver/clap/error.hh"
#include "driver/cmd/build/analyze.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

auto write_source(const tempfile& file, std::string_view source) -> void {
    std::ofstream out{file.path};
    fmt::print(out, "{}", source);
}

[[nodiscard]] auto slurp(const std::filesystem::path& p) -> std::string {
    const std::ifstream in{p, std::ios::binary};
    std::stringstream   ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("analyze command execution") {
    SECTION("A missing input file is FILE_NOT_FOUND") {
        cmd::analyze_cmd cmd{{.input_path = "non_existent_file_12345.gh"}};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("A well-formed program passes and writes nothing") {
        const tempfile src_file{"test_analyze_ok.gh"};
        write_source(src_file, "pub const main = fn(): i32 {\n    return 3;\n};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        REQUIRE(cmd.execute());
        CHECK(errors.view().empty());

        auto object{src_file.path};
        object.replace_extension(".o");
        CHECK_FALSE(path_utils::exists(object));
        object.replace_extension(".obj");
        CHECK_FALSE(path_utils::exists(object));
    }

    SECTION("A semantic error fails the analysis and is printed") {
        const tempfile src_file{"test_analyze_bad.gh"};
        write_source(src_file, "pub const main = fn(): i32 {\n    return nope;\n};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(errors.view().contains("UNDECLARED_IDENTIFIER"));
    }

    SECTION("A syntax error is printed with what the rest of the program gets wrong") {
        const tempfile src_file{"test_analyze_recovered.gh"};
        write_source(src_file,
                     "const helper = fn(): i32 {\n"
                     "    let a = 1;\n"
                     "    let b = a +;\n"
                     "    let c: bool = a;\n"
                     "    return a;\n"
                     "};\n"
                     "pub const main = fn(): i32 {\n"
                     "    return helper() + nope;\n"
                     "};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        // The syntax error, the mistake after it in the same body, and the caller's own
        CHECK(errors.view().contains("MISSING_PREFIX_PARSER"));
        CHECK(errors.view().contains("TYPE_MISMATCH"));
        CHECK(errors.view().contains("UNDECLARED_IDENTIFIER"));
        // Nothing follows from the statement that didn't parse
        CHECK_FALSE(errors.view().contains("'b'"));
        CHECK_FALSE(errors.view().contains("'helper'"));
    }

    SECTION("A syntax error alone still fails the analysis") {
        const tempfile src_file{"test_analyze_syntax_only.gh"};
        write_source(src_file, "pub const main = fn(): i32 {\n    let a = ;\n    return 0;\n};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(errors.view().contains("MISSING_PREFIX_PARSER"));
        CHECK_FALSE(errors.view().contains("TYPE_MISMATCH"));
    }

    SECTION("--emit-gir and --emit-uir write their dumps") {
        const tempfile src_file{"test_analyze_emit.gh"};
        tempfile       gir_file{"test_analyze_emit.gir"};
        tempfile       uir_file{"test_analyze_emit.uir"};
        write_source(src_file,
                     "pub const add = fn(a: i64, b: i64): i64 {\n    return a + b;\n};\n");

        cmd::analyze_cmd cmd{{
            .input_path    = src_file,
            .emit_gir_path = gir_file,
            .emit_uir_path = uir_file,
        }};
        REQUIRE(cmd.execute());
        CHECK(slurp(gir_file.path).contains("fn add("));
        CHECK(slurp(uir_file.path).contains("decl#0 VALUE add"));
    }

    SECTION("--test analyzes the tests without running them") {
        const tempfile src_file{"test_analyze_tests.gh"};
        write_source(src_file, "test \"fails when run\" {\n    @require(1 == 2);\n}\n");

        cmd::analyze_cmd cmd{{.input_path = src_file}, true};
        REQUIRE(cmd.execute());
    }

    SECTION("--test checks the test entry a build would force") {
        const tempfile src_file{"test_analyze_runner.gh"};
        write_source(src_file, "pub const test_runner = fn(): void {};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   without_test{{.input_path = src_file}, false, errors};
        REQUIRE(without_test.execute());

        cmd::analyze_cmd as_test{{.input_path = src_file}, true, errors};
        CHECK(UNWRAP_ERR(as_test.execute()) == clap::error::COMPILATION_FAILED);
        CHECK_FALSE(errors.view().empty());
    }
}

TEST_CASE("analyze runs Sema") {
    SECTION("A program writes its GIR") {
        const tempfile src_file{"test_analyze_uir.gh"};
        tempfile       gir_file{"test_analyze_uir.gir"};
        write_source(src_file,
                     "pub const add = fn(a: i64, b: i64): i64 {\n    return a + 2 * 3;\n};\n");

        cmd::analyze_cmd cmd{{
            .input_path    = src_file,
            .emit_gir_path = gir_file,
        }};
        REQUIRE(cmd.execute());
        // Sema folds the untyped `2 * 3` before it meets `a`
        CHECK(slurp(gir_file.path).contains("add i64 param.0, 6"));
    }

    SECTION("A semantic error is printed") {
        const tempfile src_file{"test_analyze_uir_bad.gh"};
        write_source(src_file, "pub const f = fn(a: i32): bool {\n    return a;\n};\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(errors.view().contains("RETURN_TYPE_MISMATCH"));
    }

    SECTION("A deprecated use is printed as a warning, which leaves the analysis passing") {
        const tempfile src_file{"test_analyze_uir_deprecated.gh"};
        write_source(src_file,
                     "@[deprecated(\"use g\")] const f = fn(): i32 { return 1; };\n"
                     "pub const main = fn(): i32 { return f(); };\n");

        std::ostringstream errors;
        cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
        REQUIRE(cmd.execute());
        CHECK(errors.view().contains("'f' is deprecated: use g"));
    }

    SECTION("A test build analyzes its tests with the entry code that runs them") {
        const tempfile src_file{"test_analyze_uir_test.gh"};
        tempfile       gir_file{"test_analyze_uir_test.gir"};
        write_source(src_file, "test \"t\" { @expect(true); }\n");

        cmd::analyze_cmd cmd{{
                                 .input_path    = src_file,
                                 .emit_gir_path = gir_file,
                             },
                             true};
        REQUIRE(cmd.execute());
        const auto gir{slurp(gir_file.path)};
        CHECK(gir.contains("test \"t\""));
        CHECK(gir.contains("__ghoti_tests"));
        CHECK(gir.contains("__ghoti_test_failed"));
        CHECK(gir.contains("__ghoti_test_take_skipped"));
        CHECK_FALSE(gir.contains("@testFunctions"));
        CHECK_FALSE(gir.contains("@expect("));
    }
}

TEST_CASE("analyze stops on a path override that names no file") {
    const tempfile src_file{"test_analyze_bad_override.gh"};
    write_source(src_file, "pub const main = fn(): i32 { return 0; };\n");

    const std::string previous{get_env("GHOTI_STDLIB").value_or("")};
    const auto        restore{gsl::finally([&] { set_env("GHOTI_STDLIB", previous); })};
    set_env("GHOTI_STDLIB", "/does/not/exist/std.gh");

    std::ostringstream errors;
    cmd::analyze_cmd   cmd{{.input_path = src_file}, false, errors};
    CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    CHECK(errors.view().contains("GHOTI_STDLIB is set to '"));
    CHECK(errors.view().contains("which is not a file"));
}

} // namespace ghoti::tests
