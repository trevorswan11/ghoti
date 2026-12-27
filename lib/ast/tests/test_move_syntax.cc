#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "helpers/ast.hh"
#include "helpers/formatter.hh"
#include "support/arena.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("`move` before a name is a move of it") {
    ghoti::arena arena;
    const auto   ast{helpers::parse("const f = fn(x: i32): i32 { return move x; };", arena)};
    std::vector<ast::node_id> moves;
    for (const auto id : ast.nodes_of<ast::move_expr>()) { moves.emplace_back(id); }
    REQUIRE(moves.size() == 1);
    const auto& moved{ast.get_as<ast::move_expr>(moves.front())};
    CHECK(ast.get_as<ast::identifier_expr>(moved.rhs).name == "x");
}

TEST_CASE("`move` stays a name unless a name follows it") {
    helpers::round_trips("const f = fn(): i32 {\n    let move = 1;\n    return move + move(2) + "
                         "a.move;\n};");
    helpers::round_trips("const move = fn(x: i32): i32 {\n    return x;\n};");
}

TEST_CASE("the formatter keeps `move x` as it is written") {
    helpers::round_trips("const f = fn(x: i32): void {\n    take(move x);\n    let y = move "
                         "z;\n    spawn(handle(move conn), move rest);\n};");
}

TEST_CASE("a capture clause lists `move x`, which `move` as a name doesn't") {
    helpers::round_trips("const f = fn(x: i32): i32 {\n    let g = fn(): i32 |move x, &y, move| {\n"
                         "        return x;\n    };\n    return g();\n};");
}

TEST_CASE("`move` binds tighter than what follows the name it takes") {
    helpers::round_trips("const f = fn(x: R): i32 {\n    let a = move x?;\n    let b = move "
                         "y!;\n    let c = move z.await;\n    return move w.into_fd();\n};");

    ghoti::arena arena;
    const auto   ast{helpers::parse("const f = fn(x: R): i32 { return move x?; };", arena)};
    for (const auto id : ast.nodes_of<ast::unwrap_expr>()) {
        CHECK(ast.get_as<ast::unwrap_expr>(id).operand.is<ast::move_expr>());
    }
}

TEST_CASE("`move` takes a field of what it names, however deep") {
    helpers::round_trips(
        "const f = fn(p: P): i32 {\n    take(move p.a);\n    take(move p.a.b, move "
        "t.0);\n    let c = move p.fut.await;\n    return move p.a.into_fd();\n};");

    ghoti::arena arena;
    const auto   ast{
        helpers::parse("const f = fn(p: P): i32 { return move p.a.into_fd(); };", arena)};
    for (const auto id : ast.nodes_of<ast::move_expr>()) {
        CHECK(ast.get_as<ast::move_expr>(id).rhs.is<ast::dot_expr>());
    }
}

TEST_CASE("a capture clause lists `move mut x`") {
    helpers::round_trips("const f = fn(x: i32): void {\n    let g = fn(): void |move mut x, &y| {\n"
                         "        x += 1;\n    };\n    g();\n};");
    helpers::test_parser_fail("const g = fn(): void |move mut x = 1| {};",
                              syntax::diagnostic{syntax::error::ILLEGAL_CLOSURE_CAPTURE, 0, 33});
}

TEST_CASE("`move` of an element is rejected where it is written") {
    helpers::test_parser_fail("const f = fn(p: P): i32 { return move p.a[0]; };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MOVE_OPERAND, 0, 33});
    helpers::test_parser_fail("const f = fn(rest...): i32 { return move rest[0]; };",
                              syntax::diagnostic{syntax::error::ILLEGAL_MOVE_OPERAND, 0, 36});
}

} // namespace ghoti::tests
