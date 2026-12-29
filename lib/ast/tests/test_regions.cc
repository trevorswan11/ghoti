#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/type.hh"
#include "helpers/ast.hh"
#include "helpers/formatter.hh"
#include "support/arena.hh"
#include "support/test.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

using syntax::error;

TEST_CASE("Regions are written the same way wherever one goes") {
    const auto source{
        GENERATE(as<std::string_view>{},
                 "const f = fn<'r>(x: &'r i32): &'r i32 {\n    return x;\n};",
                 "const f = fn<'a, 'b: 'a, 'c: 'a + 'b>(x: &'a mut T, y: []'b u8): "
                 "void {};",
                 "const f = fn<'a>(&'a self, n: i32): []'a mut T {};",
                 "const f = fn<'a>(&'a mut self): &'a mut? T {};",
                 "const f = fn<'a>(&'a mut? self): [:0]'a u8 {};",
                 "const f = fn(x: []'static align(8) u8): []'static mut? u8 {};",
                 "const Words = struct<'r> { rest: []'r u8, held: []'self mut u8 };",
                 "const P = struct<'a, 'b: 'a> { &'a i32, []'b u8 };",
                 "const P = extern struct<'r> { &'r i32, u8 };",
                 "const U = union<'r>(enum) { a: &'r i32, b: void };",
                 "const U = union<'r>(Tag) { a: &'r i32 };",
                 "const C = fn<'r>(comptime T: type): type {\n    return struct { "
                 "rest: []'r T };\n};",
                 "const f = fn<'a>(w: Words<'a>, t: geo.Pair<'a, 'static>): "
                 "Tokens<'a>(u8) {};",
                 "const f = fn<'a>(w: &'a Words<'a>): Option(&'a mut T) {};",
                 "const f = fn<'a>(w: &'a []'static u8, v: ^Words<'a>): void {};",
                 "const f = fn<'a>(o: Option(Words<'a>), s: Option([]'a u8)): void {};",
                 "const T = fn<'a>(x: &'a T): &'a U;",
                 "const f = fn(g: impl Fn<'a>(x: &'a T): &'a U): void {};",
                 "const f = fn(g: dyn Fn<'a>(x: &'a T): &'a U): void {};",
                 "const f = fn<'a>(g: impl (Fn(): void + 'a), h: impl (I + J + "
                 "'a)): impl (I + 'a) {};",
                 "const f = fn<'a>(x: auto): void where T: I + 'a, 'f: 'ev + 'a, "
                 "@TypeOf(x): 'static {};",
                 "let x: Words<'static> = y;",
                 "const H = struct<'r> { run: dyn (Fn(n: i32): i32 + 'r), w: &'r mut dyn (geo.I + "
                 "'static) };",
                 "const f = fn<'a, 's>(it: &'a dyn (I(u8)(Item = i32) + 's), g: &dyn (Fn<'b>(x: "
                 "&'b T): void + 'a)): void {};",
                 "const F = dyn (Fn(): void + 'static);",
                 "const F = dyn (Fn(): if (true) i32 else u32 + 'static);",
                 "const f = fn<'a>(g: impl (Fn(): if (c) A else B + 'a)): void {};",
                 "let f = async fn<'a>(x: &'a i32): i32 {\n    return x;\n};")};
    CAPTURE(source);
    helpers::round_trips(source);
}

TEST_CASE("An impl's regions come before its parameters") {
    helpers::round_trips("impl<'r>(T: type) Iterator for Tokens<'r>(T) {}");
    helpers::round_trips("impl<'r, 's: 'r> Pair<'r, 's> {}");
    helpers::round_trips("impl Show for Words {}");
}

TEST_CASE("A borrow's region and a slice's are kept apart, and a name's come after it") {
    ghoti::arena arena;
    const auto   ast{
        helpers::parse("const f = fn<'a, 'b>(x: &'a []'b mut u8): Words<'b> {};", arena)};
    for (const auto id : ast.nodes_of<ast::function_expr>()) {
        const auto& fn{ast.get_as<ast::function_expr>(id)};
        REQUIRE(fn.region_params.size() == 2);
        CHECK(fn.region_params[1].region.name == "b");
        CHECK(fn.region_params[1].region.at.column == 17);

        const auto param{UNWRAP(fn.parameters[0].explicit_type)};
        CHECK(param.get_modifier().is_const_ref());
        CHECK(UNWRAP(ast.borrow_region_of(param)).name == "a");
        CHECK(UNWRAP(ast.slice_region_of(param)).name == "b");
        const auto args{ast.region_args_of(fn.explicit_return_type)};
        REQUIRE(args.size() == 1);
        CHECK(args[0].name == "b");
    }
}

TEST_CASE("`'r'` is a character, and `<` before one is a comparison") {
    helpers::round_trips("const b = x < 'a' and y > 'b';");
    helpers::round_trips("const b = x < 'a';");
    helpers::round_trips("const c = 'r';");
}

TEST_CASE("The `=` of a `>=` that ends a region list starts the value") {
    CHECK(helpers::format_source("let x: Words<'r>= y;").starts_with("let x: Words<'r> = y;"));
    helpers::round_trips("const b = x >= y;");
}

TEST_CASE("What can't be a region is refused where it is written") {
    const auto [source, code, column]{GENERATE(table<std::string_view, error, usize>({
        {"const S = struct<T> { a: T };", error::EXPECTED_REGION, 17},
        {"const f = fn<'a, T>(x: T): void {};", error::EXPECTED_REGION, 17},
        {"const f = fn<>(): void {};", error::EMPTY_REGION_LIST, 12},
        {"const f = fn(x: ^'a T): void {};", error::MISPLACED_REGION, 17},
        {"const f = fn(x: &mut 'a T): void {};", error::MISPLACED_REGION, 21},
        {"const f = fn(x: [4]'a T): void {};", error::MISPLACED_REGION, 19},
        {"const T = dyn (I);", error::EXPECTED_REGION, 16},
        {"const T = dyn (I + J);", error::EXPECTED_REGION, 19},
        {"const T = dyn (Fn(): i32 + 'a + 'b);", error::UNEXPECTED_TOKEN, 30},
        {"const c = 'ab;", error::INVALID_CHARACTER_LITERAL, 10},
        {"const c = take('a);", error::INVALID_CHARACTER_LITERAL, 15},
    }))};
    CAPTURE(source);
    helpers::test_parser_fail(source, syntax::diagnostic{code, 0, column});
}

} // namespace ghoti::tests
