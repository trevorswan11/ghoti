#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "helpers/ast.hh"
#include "helpers/formatter.hh"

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

} // namespace ghoti::tests
