#include <fstream>
#include <ios>
#include <sstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/ostream.h>

#include "ast/ast.hh"
#include "ast/parser.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/format/formatter.hh"
#include "driver/cmd/format/options.hh"
#include "support/arena.hh"
#include "support/string_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Formatter formats file to out_stream") {
    tempfile src_file{"unformatted.gh"};
    {
        std::ofstream out{src_file.path, std::ios::binary};
        fmt::print(out, "const x:i32=10;\n");
    }

    std::ostringstream out_stream;
    std::ostringstream err_stream;

    const cmd::format::options opts{
        .input_paths = {src_file.path},
    };

    cmd::formatter fmt_cmd{opts, err_stream, out_stream};
    REQUIRE(fmt_cmd.execute());
    CHECK_FALSE(out_stream.view().empty());
    CHECK(out_stream.view() == "const x: i32 = 10;\n");
}

TEST_CASE("In-place formatting updates target file") {
    tempfile src_file{"to_format_inplace.gh"};
    {
        std::ofstream out{src_file.path, std::ios::binary};
        fmt::print(out, "const y:i32=42;\n");
    }

    std::ostringstream out_stream;
    std::ostringstream err_stream;

    const cmd::format::options opts{
        .input_paths    = {src_file.path},
        .write_in_place = true,
    };

    cmd::formatter fmt_cmd{opts, err_stream, out_stream};
    REQUIRE(fmt_cmd.execute());

    std::ifstream in{src_file.path, std::ios::binary};
    auto          content{string_utils::read_stream(in)};
    CHECK(content == "const y: i32 = 42;\n");
}

TEST_CASE("Check mode fails on unformatted code and succeeds on formatted code") {
    tempfile src_file{"check_test.gh"};
    {
        std::ofstream out{src_file.path, std::ios::binary};
        fmt::print(out, "const z:i32=100;\n");
    }

    std::ostringstream out_stream;
    std::ostringstream err_stream;

    const cmd::format::options opts{
        .input_paths = {src_file.path},
        .check_only  = true,
    };

    cmd::formatter fmt_cmd{opts, err_stream, out_stream};
    CHECK(UNWRAP_ERR(fmt_cmd.execute()) == clap::error::FORMATTING_FAILED);

    {
        std::ofstream out{src_file.path, std::ios::binary};
        fmt::print(out, "const z: i32 = 100;\n");
    }

    std::ostringstream out_stream2;
    std::ostringstream err_stream2;
    cmd::formatter     fmt_cmd2{opts, err_stream2, out_stream2};
    REQUIRE(fmt_cmd2.execute());
}

TEST_CASE("Syntax error in input file returns FORMATTING_FAILED") {
    tempfile src_file{"syntax_error.gh"};
    {
        std::ofstream out{src_file.path, std::ios::binary};
        fmt::print(out, "const z: i32 = ;\n");
    }

    std::ostringstream out_stream;
    std::ostringstream err_stream;

    const cmd::format::options opts{
        .input_paths = {src_file.path},
    };

    cmd::formatter fmt_cmd{opts, err_stream, out_stream};
    CHECK(UNWRAP_ERR(fmt_cmd.execute()) == clap::error::FORMATTING_FAILED);
    CHECK_FALSE(err_stream.view().empty());
}

TEST_CASE("Non-existent input file returns FORMATTING_FAILED and warns error") {
    std::ostringstream out_stream;
    std::ostringstream err_stream;

    const cmd::format::options opts{
        .input_paths = {"non_existent_file_99999.gh"},
    };

    cmd::formatter fmt_cmd{opts, err_stream, out_stream};
    CHECK(UNWRAP_ERR(fmt_cmd.execute()) == clap::error::FORMATTING_FAILED);
    CHECK_FALSE(err_stream.view().empty());
}

namespace {

// What the formatter's meaning check says about `formatted` standing in for `source`
[[nodiscard]] auto difference(std::string_view source, std::string_view formatted) -> std::string {
    ast::parser  parser{source};
    ghoti::arena arena;
    ast::AST     ast;
    REQUIRE(parser.consume(ast, arena).empty());
    return cmd::format::describe_ast_difference(ast, formatted);
}

} // namespace

TEST_CASE("A formatted text that changes the meaning is described") {
    SECTION("By the first syntax tree line that differs") {
        const auto described{difference("const x = a + b;", "const x = a - b;")};
        CHECK(described.starts_with("the syntax trees first differ at line "));
        CHECK(described.contains("before: "));
        CHECK(described.contains("after:  "));
    }

    SECTION("By its parse error, when it doesn't parse") {
        const auto described{difference("const x = 1;", "const x = ;")};
        CHECK(described.starts_with("the formatted text doesn't parse at 1:"));
    }

    SECTION("By the end of the shorter tree") {
        const auto described{difference("const x = 1;", "const x = 1;\nconst y = 2;")};
        CHECK(described.contains("before: (end)"));
    }
}

} // namespace ghoti::tests
