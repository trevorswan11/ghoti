#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/ast.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("Array size token requirement") {
    helpers::test_parser_fail(
        "[]i32{2};",
        syntax::diagnostic{syntax::error::MISSING_ARRAY_SIZE_TOKEN, std::pair{0UZ, 0UZ}});
}

TEST_CASE("No arguments with comma") {
    helpers::test_parser_fail(
        "func(,)",
        syntax::diagnostic{syntax::error::COMMA_WITH_MISSING_CALL_ARGUMENT, std::pair{0UZ, 5UZ}});
}

TEST_CASE("Non-comma separated arguments") {
    helpers::test_parser_fail("func(1 2)",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 7});
}

TEST_CASE("Non-terminated identifier") {
    helpers::test_parser_fail("foobar", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 6});
}

TEST_CASE("No index") {
    helpers::test_parser_fail(
        "arr[]", syntax::diagnostic{syntax::error::INDEX_MISSING_EXPRESSION, std::pair{0UZ, 3UZ}});
}

TEST_CASE("Illegal infix node") {
    helpers::test_parser_fail(
        "a and import std;",
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 6UZ}});
}

TEST_CASE("Non-terminated infix") {
    helpers::test_parser_fail(
        "a and;", syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 5UZ}});

    helpers::test_parser_fail(
        "a and", syntax::diagnostic{syntax::error::INFIX_MISSING_RHS, std::pair{0UZ, 2UZ}});
}

TEST_CASE("Code nested too deeply") {
    // The enclosing expression statement consumes one nesting level of its own
    const auto nested{std::string(513, '(')};
    helpers::test_parser_fail(
        nested + "1" + std::string(513, ')') + ";",
        syntax::diagnostic{syntax::error::EXPRESSION_NESTED_TOO_DEEPLY, std::pair{0UZ, 511UZ}});

    helpers::test_parser_fail(
        std::string(600, '{'),
        syntax::diagnostic{syntax::error::EXPRESSION_NESTED_TOO_DEEPLY, std::pair{0UZ, 512UZ}});

    std::string deep_array_type{"const T = "};
    for (usize i{0}; i < 600; ++i) { deep_array_type += "[]"; }
    helpers::test_parser_fail(
        deep_array_type + "u8;",
        syntax::diagnostic{syntax::error::EXPRESSION_NESTED_TOO_DEEPLY, std::pair{0UZ, 1'031UZ}});
}

TEST_CASE(
    "An overly long operator chain reports a diagnostic instead of overflowing later passes") {
    std::string chain{"a"};
    for (usize i{0}; i < 5'000; ++i) { chain += "+a"; }
    helpers::test_parser_fail(
        chain + ";",
        syntax::diagnostic{syntax::error::EXPRESSION_NESTED_TOO_DEEPLY, std::pair{0UZ, 8'193UZ}});
}

TEST_CASE("Literal and comment edge cases report targeted diagnostics") {
    helpers::test_parser_fail("\"\xFF\xFE\";",
                              syntax::diagnostic{syntax::error::INVALID_UTF8, std::pair{0UZ, 0UZ}});
    helpers::test_parser_fail(
        "/* comment */",
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal tokens report a specific diagnostic instead of a generic prefix-parser one") {
    helpers::test_parser_fail(
        "\"unterminated;",
        syntax::diagnostic{syntax::error::UNTERMINATED_STRING, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "0x;", syntax::diagnostic{syntax::error::INVALID_NUMBER_LITERAL, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "'';", syntax::diagnostic{syntax::error::INVALID_CHARACTER_LITERAL, std::pair{0UZ, 0UZ}});
    helpers::test_parser_fail(
        "'\n", syntax::diagnostic{syntax::error::INVALID_CHARACTER_LITERAL, std::pair{0UZ, 0UZ}});
    // A bad escape is reported at the escape, not the literal
    helpers::test_parser_fail(
        R"("bad \q escape";)",
        syntax::diagnostic{syntax::error::UNKNOWN_CHARACTER_ESCAPE, std::pair{0UZ, 5UZ}});

    helpers::test_parser_fail(
        "0b102;", syntax::diagnostic{syntax::error::INVALID_NUMBER_LITERAL, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "#;", syntax::diagnostic{syntax::error::UNEXPECTED_CHARACTER, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "@notABuiltin(1);",
        syntax::diagnostic{syntax::error::UNKNOWN_BUILTIN, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Unclosed implicit initializer") {
    helpers::test_parser_fail(
        ".{", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 2UZ}});

    helpers::test_parser_fail(
        ".{ .a = 2", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 9UZ}});
}

TEST_CASE("Unclosed explicit initializer") {
    helpers::test_parser_fail(
        "T{", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 2UZ}});

    helpers::test_parser_fail(
        "T{ .a = 2", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 9UZ}});
}

TEST_CASE("Malformed initializer key-value") {
    helpers::test_parser_fail(
        "T{ .a = };",
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 8UZ}});
}

TEST_CASE("Non-ident label") {
    helpers::test_parser_fail(
        "2: {};", syntax::diagnostic{syntax::error::ILLEGAL_LABEL, std::pair{0UZ, 1UZ}});
    // No `break` could name one of these
    helpers::test_parser_fail(
        "i32: {};", syntax::diagnostic{syntax::error::ILLEGAL_LABEL, std::pair{0UZ, 3UZ}});
    helpers::test_parser_fail(
        "type: {};", syntax::diagnostic{syntax::error::ILLEGAL_LABEL, std::pair{0UZ, 4UZ}});
}

TEST_CASE("Illegal label expressions") {
    const auto expected_diag = [](usize ln = 0UZ, usize col = 3UZ) -> syntax::diagnostic {
        return {syntax::error::ILLEGAL_LABEL_EXPRESSION, std::pair{ln, col}};
    };

    helpers::test_parser_fail("a: 3;", expected_diag());
    helpers::test_parser_fail("a: b;", expected_diag());
    helpers::test_parser_fail("a: b();", expected_diag());
    helpers::test_parser_fail("a: b: c: {};", expected_diag(0, 6));
}

TEST_CASE("Illegal label statements") {
    const auto expected_diag = [] -> syntax::diagnostic {
        return {syntax::error::ILLEGAL_LABEL_STATEMENT, std::pair{0UZ, 3UZ}};
    };

    helpers::test_parser_fail("a: defer 3;", expected_diag());
    helpers::test_parser_fail("a: return 3;", expected_diag());
}

TEST_CASE("Prefix without operand") {
    helpers::test_parser_fail(
        ".", syntax::diagnostic{syntax::error::PREFIX_MISSING_OPERAND, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "!;", syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 1UZ}});
}

TEST_CASE("Missing inner member of dot expression") {
    helpers::test_parser_fail("A. ;", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 3});
}

TEST_CASE("Illegal inner member of dot expression") {
    helpers::test_parser_fail("A.(b);", syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 2});
}

TEST_CASE("A probe takes a block of code and nothing else") {
    helpers::test_parser_fail(
        "const ok = @compiles(1 + 2);",
        syntax::diagnostic{syntax::error::PROBE_WITHOUT_BLOCK, std::pair{0UZ, 21UZ}});
    helpers::test_parser_fail(
        "const found = @compileErrors();",
        syntax::diagnostic{syntax::error::PROBE_WITHOUT_BLOCK, std::pair{0UZ, 29UZ}});
    helpers::test_parser_fail(
        "const ok = @compiles({ _ = 1; }, 2);",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 33UZ}});
}

TEST_CASE("A syntax error in a probe's block is still an error") {
    helpers::test_parser_fail(
        "const ok = @compiles({ let = ; });",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 27UZ}});
}

} // namespace ghoti::tests
