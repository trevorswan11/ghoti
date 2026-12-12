#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"
#include "helpers/formatter.hh"

namespace ghoti::tests {

using helpers::format_source;

namespace {

template <typename Expr> auto first_decl_value(const ast::AST& ast) -> const Expr& {
    const auto& decl{ast.get_as<ast::decl_stmt>(*ast.begin())};
    return ast.get_as<Expr>(*decl.value);
}

auto tuple_body_error(std::string_view message, usize column) -> syntax::diagnostic {
    return {std::string{message}, syntax::error::ILLEGAL_TUPLE_BODY, std::pair{0UZ, column}};
}

constexpr std::string_view MIXED{"A struct body cannot mix named fields and tuple elements"};
constexpr std::string_view ONLY_TYPES{
    "A tuple holds only its element types; declare members, attributes and `@cfg` groups on a "
    "named struct that wraps it"};

} // namespace

TEST_CASE("a struct body of bare types is a tuple") {
    ghoti::arena arena;
    const auto   ast{helpers::parse("const T = struct { i32, []u8, ^Node };", arena)};
    const auto&  tuple{first_decl_value<ast::struct_expr>(ast)};
    CHECK(tuple.is_tuple());
    CHECK(tuple.elements.size() == 3);
    CHECK(tuple.fields.empty());
    CHECK(tuple.members.empty());
    CHECK_FALSE(tuple.is_extern);
}

TEST_CASE("a tuple takes one element, a trailing comma, and `extern`") {
    ghoti::arena arena;
    const auto   one{helpers::parse("const T = struct { i32 };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(one).elements.size() == 1);

    const auto trailing{helpers::parse("const T = struct { i32, bool, };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(trailing).elements.size() == 2);

    const auto c_layout{helpers::parse("const T = extern struct { i32, f64 };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(c_layout).is_tuple());
    CHECK(first_decl_value<ast::struct_expr>(c_layout).is_extern);
}

TEST_CASE("tuples nest and hold any type expression") {
    ghoti::arena arena;
    const auto   ast{helpers::parse(
        "const T = struct { struct { i32, bool }, fn(x: i32): bool, &dyn Writer, [4]u8 };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(ast).elements.size() == 4);

    const auto c_types{helpers::parse(
        "const T = struct { extern struct { i32 }, extern fn(x: i32): i32 };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(c_types).elements.size() == 2);
}

TEST_CASE("a tuple's last element may spread a pack") {
    ghoti::arena arena;
    const auto   spread{helpers::parse("const T = struct { Ts... };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(spread).spreads_pack);
    CHECK(first_decl_value<ast::struct_expr>(spread).elements.size() == 1);

    const auto after{helpers::parse("const T = struct { H, []u8, Ts..., };", arena)};
    CHECK(first_decl_value<ast::struct_expr>(after).spreads_pack);
    CHECK(first_decl_value<ast::struct_expr>(after).elements.size() == 3);
    CHECK_FALSE(
        first_decl_value<ast::struct_expr>(helpers::parse("const T = struct { A, B };", arena))
            .spreads_pack);

    helpers::test_parser_fail("struct { Ts..., i32 };",
                              syntax::diagnostic{"A pack spread must be a tuple's last element",
                                                 syntax::error::PACK_EXPANSION_MISPLACED,
                                                 std::pair{0UZ, 16UZ}});
    DISCARD(helpers::parse("impl(Ts: type...) I for struct { bool, Ts... } {}", arena));
}

TEST_CASE("a positional literal spreads a pack or tuple") {
    ghoti::arena arena;
    const auto   ast{helpers::parse("const t = .{ 0, args..., 9 };", arena)};
    const auto&  init{first_decl_value<ast::initializer_expr>(ast)};
    REQUIRE(init.initializers.size() == 3);
    CHECK_FALSE(init.initializers[0].spread);
    CHECK(init.initializers[1].spread);
    CHECK_FALSE(init.initializers[2].spread);
    DISCARD(helpers::parse("const b = T{ t..., u... };", arena));

    CHECK(format_source("const t = .{0,args ...,9};") == "const t = .{ 0, args..., 9 };\n");
    CHECK(format_source("const s = @Tuple(&.{ Ts... });") == "const s = @Tuple(&.{ Ts... });\n");

    helpers::test_parser_fail("const t = .{ .a = args... };",
                              syntax::diagnostic{"A named field takes one value, not a spread pack",
                                                 syntax::error::PACK_EXPANSION_MISPLACED,
                                                 std::pair{0UZ, 22UZ}});
    helpers::test_parser_fail(
        "let .{ |a|... } = t;",
        syntax::diagnostic{"A pattern lists a pattern for each value, so it can't spread a pack",
                           syntax::error::PACK_EXPANSION_MISPLACED,
                           std::pair{0UZ, 10UZ}});
}

TEST_CASE("a tuple type takes a pointer or reference modifier") {
    ghoti::arena arena;
    DISCARD(helpers::parse("let mut p: ^mut struct { i32, bool } = undefined;", arena));
    DISCARD(helpers::parse("const f = fn(t: &struct { i32, bool }): i32 { return t.0; };", arena));
    CHECK(format_source("let mut p: ^mut struct {i32,bool} = undefined;") ==
          "let mut p: ^mut struct { i32, bool } = undefined;\n");
}

TEST_CASE("an empty or named struct body is not a tuple") {
    ghoti::arena arena;
    const auto   empty{helpers::parse("const T = struct {};", arena)};
    CHECK_FALSE(first_decl_value<ast::struct_expr>(empty).is_tuple());

    const auto named{helpers::parse("const T = struct { a: i32, pub b: bool };", arena)};
    CHECK_FALSE(first_decl_value<ast::struct_expr>(named).is_tuple());
    CHECK(first_decl_value<ast::struct_expr>(named).fields.size() == 2);
}

TEST_CASE("a tuple type is usable as a type annotation") {
    ghoti::arena arena;
    DISCARD(helpers::parse(
        "const divmod = fn(a: u32, b: u32): struct { u32, u32 } { return .{ a / b, a % b }; };",
        arena));
    DISCARD(helpers::parse("let mut t: struct { i32, bool } = undefined;", arena));
}

TEST_CASE("a struct body cannot mix named fields and tuple elements") {
    helpers::test_parser_fail("struct { i32, b: bool };", tuple_body_error(MIXED, 14));
    helpers::test_parser_fail("struct { a: i32, bool };", tuple_body_error(MIXED, 17));
}

TEST_CASE("a tuple body holds only element types") {
    SECTION("member after a comma") {
        helpers::test_parser_fail("struct { i32, const x = 1; };",
                                  tuple_body_error(ONLY_TYPES, 14));
    }
    SECTION("member after an element") {
        helpers::test_parser_fail("struct { i32 const x = 1; };", tuple_body_error(ONLY_TYPES, 13));
    }
    SECTION("pub element") {
        helpers::test_parser_fail("struct { i32, pub bool };", tuple_body_error(ONLY_TYPES, 14));
    }
    SECTION("attributes") {
        helpers::test_parser_fail("struct { i32, @[align(4)] bool };",
                                  tuple_body_error(ONLY_TYPES, 14));
    }
    SECTION("default value") {
        helpers::test_parser_fail(
            "struct { i32 = 3, bool };",
            tuple_body_error("A tuple element cannot have a default value", 13));
    }
    SECTION("packed") {
        helpers::test_parser_fail("packed struct { u3, u5 };",
                                  tuple_body_error("A tuple cannot be `packed`", 7));
    }
}

TEST_CASE("a tuple element is read by its index after a `.`") {
    ghoti::arena arena;
    const auto   ast{helpers::parse("const x = t.0.1;", arena)};
    const auto&  outer{first_decl_value<ast::dot_expr>(ast)};
    CHECK(ast.get_as<ast::identifier_expr>(outer.member).name == "1");
    const auto& inner{ast.get_as<ast::dot_expr>(ast::node_id{outer.object})};
    CHECK(ast.get_as<ast::identifier_expr>(inner.member).name == "0");

    DISCARD(helpers::parse("const y = f(a).10.len + s.items[t.2].0;", arena));
    DISCARD(helpers::parse("const r = t.0..t.1;", arena));
}

TEST_CASE("a tuple element index is a plain decimal integer") {
    helpers::test_parser_fail(
        "t.01;",
        syntax::diagnostic{"A tuple element index cannot have a leading zero, found '01'",
                           syntax::error::ILLEGAL_IDENTIFIER,
                           std::pair{0UZ, 2UZ}});
}

TEST_CASE("formatter lays a tuple type out like an argument list") {
    CHECK(format_source("const T = struct {i32,bool};") == "const T = struct { i32, bool };\n");
    CHECK(format_source("const T = extern  struct { i32 };") ==
          "const T = extern struct { i32 };\n");
    CHECK(format_source("const f = fn(): struct { u32, struct { u8, u8 } } { return g(); };") ==
          "const f = fn(): struct { u32, struct { u8, u8 } } {\n    return g();\n};\n");

    CHECK(format_source("const T = struct {H,Ts ...};") == "const T = struct { H, Ts... };\n");
    CHECK(format_source("const T = struct { i32, bool, };") == R"(const T = struct {
    i32,
    bool,
};
)");
    CHECK(format_source(R"(const T = struct {
    i32, // count
    bool,
};
)") == R"(const T = struct {
    i32, // count
    bool,
};
)");
}

TEST_CASE("formatter writes a tuple element index bare") {
    CHECK(format_source("const x = t . 0 . 1;") == "const x = t.0.1;\n");
    CHECK(format_source("const x = t.@\"0\";") == "const x = t.@\"0\";\n");
    CHECK(format_source("t.0 = t.1.len;") == "t.0 = t.1.len;\n");
    CHECK(format_source("const a = .@\"1\";") == "const a = .@\"1\";\n");
    CHECK(format_source("const p = P{ .@\"0\" = 1 };") == "const p = P{ .@\"0\" = 1 };\n");
}

} // namespace ghoti::tests
