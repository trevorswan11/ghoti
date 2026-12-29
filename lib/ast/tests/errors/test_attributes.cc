#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "helpers/ast.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("Attribute list names must be known attributes") {
    helpers::test_parser_fail(
        "@[bogus] const a = 1;",
        syntax::diagnostic{syntax::error::UNKNOWN_ATTRIBUTE, std::pair{0UZ, 2UZ}});
    helpers::test_parser_fail(
        "@[1] const a = 1;",
        syntax::diagnostic{syntax::error::UNKNOWN_ATTRIBUTE, std::pair{0UZ, 2UZ}});
}

TEST_CASE("Attribute arguments are checked against the attribute's arity") {
    helpers::test_parser_fail(
        "@[discardable(true, false)] const f = fn(): i32 { return 0; };",
        syntax::diagnostic{syntax::error::ATTRIBUTE_ARITY, std::pair{0UZ, 2UZ}});
}

TEST_CASE("An attribute may appear once, in a single list") {
    helpers::test_parser_fail(
        "@[discardable, discardable] const f = fn(): i32 { return 0; };",
        syntax::diagnostic{syntax::error::DUPLICATE_ATTRIBUTE, std::pair{0UZ, 15UZ}});
    helpers::test_parser_fail(
        "@[discardable] @[discardable] const f = fn(): i32 { return 0; };",
        syntax::diagnostic{syntax::error::DUPLICATE_ATTRIBUTE, std::pair{0UZ, 15UZ}});
}

TEST_CASE("An attribute list may not be empty") {
    helpers::test_parser_fail(
        "@[] const a = 1;",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 0UZ}});
}

TEST_CASE("A parameter takes only the attributes made for one") {
    helpers::test_parser_fail(
        "const f = fn(@[discardable] x: i32): void {};",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 13UZ}});
    helpers::test_parser_fail(
        "const f = fn(@[releases(x, y)] x: i32): void {};",
        syntax::diagnostic{syntax::error::ATTRIBUTE_ARITY, std::pair{0UZ, 15UZ}});
}

TEST_CASE("An attribute list must precede a declaration or function literal") {
    helpers::test_parser_fail(
        "@[discardable] 1 + 2;",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 15UZ}});
    helpers::test_parser_fail(
        "const f = @[discardable] 5;",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 25UZ}});
    helpers::test_parser_fail(
        "const f = @[discardable] fn(): i32;",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 25UZ}});
}

TEST_CASE("An import takes only the attributes that say how a C header is linked") {
    helpers::test_parser_fail(
        "@[inline(.always)] import c \"a.h\" as a;",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 19UZ}});
    helpers::test_parser_fail(
        R"(@[link("x")] import "a.gh" as a;)",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 13UZ}});
    for (const auto* source :
         {"@[link(3)] import c \"a.h\" as a;", R"(@[link("")] import c "a.h" as a;)"}) {
        helpers::test_parser_fail(
            source,
            syntax::diagnostic{syntax::error::ATTRIBUTE_ARITY,
                               std::pair{0UZ, std::string_view{source}.find("import")}});
    }
}

TEST_CASE("An impl takes only the attributes that keep or drop it") {
    helpers::test_parser_fail(
        "@[discardable] impl P {}",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 15UZ}});
}

} // namespace ghoti::tests
