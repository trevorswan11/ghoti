#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/arena.hh"
#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"

namespace ghoti::tests {

TEST_CASE("Removed and malformed literal suffixes are rejected") {
    const auto err = [](std::string_view msg, syntax::error e) {
        return syntax::diagnostic{std::string{msg}, e, 0, 0};
    };
    constexpr auto needs_width{"integer literal suffix needs a width, e.g. 42u8"};

    helpers::test_parser_fail("42u;", err(needs_width, syntax::error::INVALID_NUMBER_LITERAL));
    helpers::test_parser_fail("42i;", err(needs_width, syntax::error::INVALID_NUMBER_LITERAL));
    helpers::test_parser_fail("42i0;", err(needs_width, syntax::error::INVALID_NUMBER_LITERAL));
    helpers::test_parser_fail(
        "1.0f;",
        err("float literal suffix needs a width, e.g. 1.0f32; valid widths are 16/32/64/80/128",
            syntax::error::FLOAT_OVERFLOW));

    // An integer suffix on a float says so, instead of calling the literal an overflow
    constexpr auto int_on_float{"A float literal can't take an integer suffix; use a float suffix "
                                "like `f32`, or write an integer"};
    helpers::test_parser_fail("1.5z;", err(int_on_float, syntax::error::INVALID_NUMBER_LITERAL));
    helpers::test_parser_fail("1e2u8;", err(int_on_float, syntax::error::INVALID_NUMBER_LITERAL));

    // A `.` needs a digit after it, as in Zig
    helpers::test_parser_fail("1.e5;",
                              err("A '.' in a number needs a digit after it, as in `1.0e5`",
                                  syntax::error::INVALID_NUMBER_LITERAL));
}

TEST_CASE("`u0` is a literal suffix, since `u0` is a type") {
    ghoti::arena arena;
    DISCARD(helpers::parse("const z = 0u0;", arena));
}

TEST_CASE("Character escape errors") {
    helpers::test_parser_fail(
        "'\\f';",
        syntax::diagnostic{
            "Unknown escape sequence '\\f'", syntax::error::UNKNOWN_CHARACTER_ESCAPE, 0, 1});
}

TEST_CASE("Float literals past quad's range parse") {
    ghoti::arena arena;
    const auto   source{GENERATE(as<std::string_view>{},
                                 "1023.234612e234000f64;",
                                 "1023.234612e234000;",
                                 "0x1p20000;",
                                 "0x1p-20000;",
                                 "1e-999999;")};
    CHECK_FALSE(helpers::parse(source, arena).empty());
}

TEST_CASE("An integer literal of any length parses exactly") {
    const auto   long_literal{std::string(1'200, '1') + ";"};
    ghoti::arena arena;
    const auto   ast{helpers::parse(long_literal, arena)};
    CHECK_FALSE(ast.empty());
}

} // namespace ghoti::tests
