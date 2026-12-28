#include <algorithm>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "ast/ast.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "helpers/ast.hh"
#include "support/arena.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("If without condition") {
    helpers::test_parser_fail(
        "if () b;", syntax::diagnostic{syntax::error::IF_MISSING_CONDITION, std::pair{0UZ, 0UZ}});
}

TEST_CASE("If with illegal consequence") {
    helpers::test_parser_fail("if (a) import std;",
                              syntax::diagnostic{syntax::error::ILLEGAL_IF_BRANCH, 0, 7});
}

TEST_CASE("If with illegal alternate") {
    helpers::test_parser_fail("if (a) {} else import std;",
                              syntax::diagnostic{syntax::error::ILLEGAL_IF_BRANCH, 0, 15});
}

TEST_CASE("An `if` expression whose branch ends on `;` ends the statement it is in") {
    ghoti::arena arena;
    const auto   tree{helpers::parse(
        "const f = fn(p: &mut u8, c: bool): void { let x: u8 = if (c) 1 else 2;\n*p += x; };",
        arena)};
    const auto   nodes{tree.all_nodes()};
    const auto   block{
        std::ranges::find_if(nodes, [](ast::node_id id) { return id.is<ast::block_stmt>(); })};
    REQUIRE(block != nodes.end());
    CHECK(tree.get_as<ast::block_stmt>(*block).statements.size() == 2);
}

TEST_CASE("`if !comptime` takes no condition, and `!` stands before nothing else") {
    helpers::test_parser_fail("if !comptime (a) {};",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 13});
    helpers::test_parser_fail("if !a {};",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 3});
}

TEST_CASE("Match without condition") {
    helpers::test_parser_fail(
        "match () { b => c, };",
        syntax::diagnostic{syntax::error::MATCH_EXPR_MISSING_CONDITION, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail("match { b => c, };",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 6});
}

TEST_CASE("Armless match expression") {
    helpers::test_parser_fail(
        "match (a) {};",
        syntax::diagnostic{syntax::error::ARMLESS_MATCH_EXPR, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Malformed arm pattern") {
    helpers::test_parser_fail("match {  => c, };",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 6});

    helpers::test_parser_fail(
        "match (a) { for (0..3) |i| { let mut a: i32 = undefined; } => c };",
        syntax::diagnostic{syntax::error::ILLEGAL_MATCH_PATTERN, std::pair{0UZ, 12UZ}});
}

TEST_CASE("Illegal match arm dispatch") {
    helpers::test_parser_fail("match (a) { b => import std; };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MATCH_ARM, 0, 17});
}

TEST_CASE("Arm missing fat arrow") {
    helpers::test_parser_fail("match (a) { b c, };",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 14});
}

TEST_CASE("Arm separated by semicolon instead of comma") {
    helpers::test_parser_fail("match (a) { b => c; c => d, };",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 18});
}

TEST_CASE("Illegal match catch-all") {
    helpers::test_parser_fail("match (a) { b => c, _ => f, _ => g, };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MATCH_CATCH_ALL, 0, 28});
}

TEST_CASE("Catch-all cannot be part of a multi-value match arm") {
    helpers::test_parser_fail("match (a) { _, b => c, };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MATCH_CATCH_ALL, 0, 15});
    helpers::test_parser_fail("match (a) { b, _ => c, };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MATCH_CATCH_ALL, 0, 15});
}

TEST_CASE("Illegal match arm capture modifier on a discarded capture") {
    helpers::test_parser_fail("match (a) { b |&mut _| => c, };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 20});

    helpers::test_parser_fail("match (a) { b |^ _| => c, };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 17});
}

TEST_CASE("A match arm captures in its pattern, never after its arrow") {
    helpers::test_parser_fail("match (a) { .b => |c| c };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 18});
    helpers::test_parser_fail("match (a) { _ => |c| c };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 17});
    helpers::test_parser_fail("match (a) { .b => |&mut c| c };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 18});
    helpers::test_parser_fail("match (a) { 1..5 => |c| c };",
                              syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, 0, 20});
}

TEST_CASE("Malformed nested patterns") {
    SECTION("A capture can't bind a second name") {
        helpers::test_parser_fail("match (a) { .b(|c| |d|) => e, };",
                                  syntax::diagnostic{syntax::error::ILLEGAL_MATCH_PATTERN, 0, 19});
    }

    SECTION("A discard can't bind a name") {
        helpers::test_parser_fail("match (a) { .b(_ |d|) => e, };",
                                  syntax::diagnostic{syntax::error::ILLEGAL_MATCH_PATTERN, 0, 17});
    }

    SECTION("A guarded catch-all doesn't take the catch-all's place") {
        helpers::test_parser_fail(
            "match (a) { _ if b => c, _ => d, _ => e, };",
            syntax::diagnostic{syntax::error::ILLEGAL_MATCH_CATCH_ALL, 0, 33});
    }
}

TEST_CASE("Malformed `if` / `while` captures") {
    helpers::test_parser_fail(
        "if (a) {} else |e| {};",
        syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, std::pair{0UZ, 10UZ}});
    helpers::test_parser_fail(
        "while (a) {} else |e| {};",
        syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, std::pair{0UZ, 13UZ}});
    helpers::test_parser_fail(
        "if (a) |&mut _| {};",
        syntax::diagnostic{syntax::error::ILLEGAL_CAPTURE, std::pair{0UZ, 13UZ}});
}

} // namespace ghoti::tests
