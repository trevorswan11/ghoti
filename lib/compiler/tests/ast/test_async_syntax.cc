#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"
#include "helpers/formatter.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

auto first_function(const ast::AST& ast) -> const ast::function_expr& {
    const auto& decl{ast.get_as<ast::decl_stmt>(*ast.begin())};
    return ast.get_as<ast::function_expr>(*decl.value);
}

} // namespace

TEST_CASE("`async fn` and `gen fn` mark the function literal") {
    ghoti::arena arena;
    CHECK(first_function(helpers::parse("const f = async fn(): i32 { return 1; };", arena)).kind ==
          ast::function_kind::ASYNC);
    CHECK(first_function(helpers::parse("const f = gen fn(): i32 { yield 1; };", arena)).kind ==
          ast::function_kind::GEN);
    CHECK(first_function(helpers::parse("const f = fn(): i32 { return 1; };", arena)).kind ==
          ast::function_kind::PLAIN);
    CHECK(first_function(helpers::parse("const f = @[discardable] async fn(): void {};", arena))
              .kind == ast::function_kind::ASYNC);
}

TEST_CASE("`async` and `gen` stay names unless `fn` follows") {
    helpers::round_trips("const f = fn(): i32 {\n    let async = 1;\n    let gen = async + 1;\n    "
                         "return gen;\n};");
    helpers::round_trips("const x = a.async + b.gen;");
}

TEST_CASE("`x.await` is a postfix await, and `x.@\"await\"` a member") {
    ghoti::arena arena;
    const auto   ast{helpers::parse("const v = f(x).await;", arena)};
    const auto&  decl{ast.get_as<ast::decl_stmt>(*ast.begin())};
    REQUIRE(decl.value->is<ast::await_expr>());
    CHECK(ast.get_as<ast::await_expr>(*decl.value).operand.is<ast::call_expr>());

    const auto member{helpers::parse("const v = x.@\"await\";", arena)};
    CHECK(member.get_as<ast::decl_stmt>(*member.begin()).value->is<ast::dot_expr>());
}

TEST_CASE("the formatter keeps `async fn`, `gen fn`, `.await` and `yield`") {
    helpers::round_trips("const f = async fn(s: &mut S): i32 {\n    let n = s.read().await?;\n    "
                         "return n;\n};");
    helpers::round_trips("const f = gen fn(n: u32): u32 {\n    for (0..n) |i| {\n        if (i % 2 "
                         "== 0) yield i;\n    }\n};");
    helpers::round_trips(
        "const R = interface {\n    pub const read = async fn(&mut self): usize;\n};");
    helpers::round_trips("const v = x.@\"await\";");
    CHECK(helpers::format_source("const f = gen fn(): i32 { yield 1; };") ==
          "const f = gen fn(): i32 {\n    yield 1;\n};\n");
}

TEST_CASE("`await` and `yield` are reserved") {
    helpers::test_parser_fail("let await = 3;",
                              syntax::diagnostic{"Expected an identifier, found 'await'",
                                                 syntax::error::UNEXPECTED_TOKEN,
                                                 std::pair{0UZ, 4UZ}});
    helpers::test_parser_fail("let yield = 3;",
                              syntax::diagnostic{"Expected an identifier, found 'yield'",
                                                 syntax::error::UNEXPECTED_TOKEN,
                                                 std::pair{0UZ, 4UZ}});
}

TEST_CASE("async functions, generators, `.await` and `yield` aren't analyzed yet") {
    CHECK(helpers::raised("const f = async fn(): i32 { return 1; };\npub const main = fn(): void "
                          "{ _ = f; };",
                          sema::error::NOT_IMPLEMENTED));
    CHECK(helpers::raised("const f = gen fn(): i32 { yield 1; };\npub const main = fn(): void "
                          "{ _ = f; };",
                          sema::error::NOT_IMPLEMENTED));
    CHECK(helpers::raised("const f = fn(x: i32): i32 { return x.await; };\npub const main = "
                          "fn(): i32 { return f(1); };",
                          sema::error::NOT_IMPLEMENTED));
    CHECK(helpers::raised("const f = fn(): void { yield 1; };\npub const main = fn(): void { "
                          "f(); };",
                          sema::error::NOT_IMPLEMENTED));
}

} // namespace ghoti::tests
