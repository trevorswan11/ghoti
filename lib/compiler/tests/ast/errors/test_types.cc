#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/syntax/error.hh"
#include "compiler/syntax/parser.hh"
#include "helpers/ast.hh"

namespace ghoti::tests {

TEST_CASE("Function type restrictions") {
    using namespace std::string_view_literals;
    const auto expected_diag = [] -> syntax::diagnostic {
        return {syntax::error::ILLEGAL_FUNCTION_TYPE_MODIFIER, std::pair{0UZ, 11UZ}};
    };

    const auto illegal{GENERATE("let mut a: &mut fn(): void;"sv,
                                "let mut a: ^mut fn(): void;"sv,
                                "let mut a: &mut extern fn(): void;"sv,
                                "let mut a: &mut dyn Fn(): void;"sv)};
    helpers::test_parser_fail(illegal, expected_diag());
}

TEST_CASE("An `extern fn` type literal cannot carry a body") {
    helpers::test_parser_fail(
        "const f = extern fn(): void { };",
        syntax::diagnostic{syntax::error::EXPLICIT_FN_TYPE_HAS_BODY, std::pair{0UZ, 17UZ}});
}

TEST_CASE("Bodied function type") {
    helpers::test_parser_fail(
        "let mut a: ^mut fn(): void { b; };",
        syntax::diagnostic{syntax::error::EXPLICIT_FN_TYPE_HAS_BODY, std::pair{0UZ, 16UZ}});
}

TEST_CASE("Function return type restrictions") {
    helpers::test_parser_fail(
        "let mut a: fn(): &void;",
        syntax::diagnostic{syntax::error::ILLEGAL_VOID_TYPE_MODIFIER, std::pair{0UZ, 17UZ}});

    helpers::test_parser_fail(
        "let mut a: fn(): &type;",
        syntax::diagnostic{syntax::error::ILLEGAL_TYPE_TYPE_MODIFIER, std::pair{0UZ, 17UZ}});

    helpers::test_parser_fail(
        "let mut a: fn(): &noreturn;",
        syntax::diagnostic{syntax::error::ILLEGAL_NORETURN_TYPE_MODIFIER, std::pair{0UZ, 17UZ}});
}

TEST_CASE("mut on a type without a pointer, reference, or slice") {
    const syntax::diagnostic bare{syntax::error::ILLEGAL_VALUE_MUT_MODIFIER, std::pair{0UZ, 11UZ}};
    helpers::test_parser_fail("let mut a: mut i32 = 1;", syntax::diagnostic{bare});
    helpers::test_parser_fail("let mut a: mut mut i32 = 1;", syntax::diagnostic{bare});
    helpers::test_parser_fail(
        "let mut a: mut volatile i32 = 1;",
        syntax::diagnostic{syntax::error::ILLEGAL_VALUE_MUT_MODIFIER, std::pair{0UZ, 11UZ}});
    helpers::test_parser_fail(
        "let mut a: []mut mut volatile i32 = undefined;",
        syntax::diagnostic{syntax::error::ILLEGAL_VALUE_MUT_MODIFIER, std::pair{0UZ, 17UZ}});
}

TEST_CASE("`mut` on a sized array is an error, with a fix that drops it") {
    const auto sized{[](usize column) {
        return syntax::diagnostic{syntax::error::ILLEGAL_VALUE_MUT_MODIFIER,
                                  std::pair{0UZ, column}};
    }};
    helpers::test_parser_fail("let mut a: [4]mut u8 = undefined;", sized(14));
    helpers::test_parser_fail("let mut a: [3][2]mut u8 = undefined;", sized(17));
    helpers::test_parser_fail("let mut a: [4]mut? u8 = undefined;", sized(14));
    helpers::test_parser_fail("let mut a = [_]mut u8{ 1, 2 };", sized(15));

    syntax::parser p{"let mut a: [4]mut u8 = undefined;"};
    ghoti::arena   arena;
    ast::AST       ast;
    const auto     errors{p.consume(ast, arena)};
    REQUIRE(errors.size() == 1);
    const auto fixes{errors[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    REQUIRE(fixes[0].edits.size() == 1);
    CHECK(fixes[0].edits[0].replacement.empty());
    CHECK(fixes[0].edits[0].span.start.column == 14);
    CHECK(fixes[0].edits[0].span.end.column == 18);
}

} // namespace ghoti::tests
