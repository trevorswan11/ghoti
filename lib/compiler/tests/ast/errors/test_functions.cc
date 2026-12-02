#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"

namespace ghoti::tests {

TEST_CASE("Function missing return type") {
    helpers::test_parser_fail(
        "fn(^mut this, a: A, b: ^B, );",
        syntax::diagnostic{"Expected ':', found ';'", syntax::error::UNEXPECTED_TOKEN, 0, 28});

    helpers::test_parser_fail("fn(^mut this, a: A, b: ^B, ): ;",
                              syntax::diagnostic{"Expected an expression, found ';'",
                                                 syntax::error::MISSING_PREFIX_PARSER,
                                                 std::pair{0UZ, 30UZ}});

    helpers::test_parser_fail("fn(^mut this, a: A, b: ^B, ): ",
                              syntax::diagnostic{"Expected a type, found the end of input",
                                                 syntax::error::MISSING_EXPLICIT_TYPE,
                                                 std::pair{0UZ, 28UZ}});
}

TEST_CASE("An untyped parameter with a default reports a diagnostic instead of crashing") {
    helpers::test_parser_fail("fn(x = 1): i32;",
                              syntax::diagnostic{"Function parameters must be explicitly typed",
                                                 syntax::error::MISSING_EXPLICIT_TYPE,
                                                 std::pair{0UZ, 7UZ}});
}

TEST_CASE("Function parameter missing type") {
    helpers::test_parser_fail(
        "fn(^mut this, a): i32;",
        syntax::diagnostic{"Expected ':', found ')'", syntax::error::UNEXPECTED_TOKEN, 0, 15});
}

TEST_CASE("Out-of-place self parameter") {
    helpers::test_parser_fail(
        "fn(a: A, &self): i32;",
        syntax::diagnostic{
            "Expected an identifier, found '&'", syntax::error::ILLEGAL_IDENTIFIER, 0, 9});

    helpers::test_parser_fail(
        "fn(a: A, self): i32;",
        syntax::diagnostic{"Expected ':', found ')'", syntax::error::UNEXPECTED_TOKEN, 0, 13});
}

TEST_CASE("Illegal self parameter modifier") {
    helpers::test_parser_fail(
        "fn(volatile self): i32 {};",
        syntax::diagnostic{
            "Self parameters cannot be marked volatile; they must be values, refs, or pointers",
            syntax::error::ILLEGAL_SELF_PARAMETER_MODIFIER,
            std::pair{0UZ, 3UZ}});
    helpers::test_parser_fail(
        "fn(mut volatile self): i32 {};",
        syntax::diagnostic{"`mut volatile T` is just `volatile T`: a value's mutability comes from "
                           "`let mut`, not its type",
                           syntax::error::ILLEGAL_VALUE_MUT_MODIFIER,
                           std::pair{0UZ, 3UZ}});
}

TEST_CASE("Self parameter modifier without a name") {
    const auto modifier{GENERATE("&", "&mut", "^", "^mut")};

    helpers::test_parser_fail(
        fmt::format("fn({}): i32;", modifier),
        syntax::diagnostic{"A `&` or `^` self parameter needs a name, like `&self`",
                           syntax::error::ILLEGAL_SELF_PARAMETER_MODIFIER,
                           std::pair{0UZ, 3UZ}});
}

TEST_CASE("Out-of-place variadic parameter") {
    helpers::test_parser_fail(
        "fn(a: A, ..., b: B): i32;",
        syntax::diagnostic{
            "Expected ')', found an identifier", syntax::error::UNEXPECTED_TOKEN, 0, 14});
}

TEST_CASE("A function type cannot give a parameter a default value") {
    helpers::test_parser_fail(
        "fn(a: A = 2): i32;",
        syntax::diagnostic{"Only a function with a body or an interface method signature can give "
                           "a parameter a default value",
                           syntax::error::FN_PARAMETER_HAS_DEFAULT_VALUE,
                           std::pair{0UZ, 10UZ}});
}

TEST_CASE("An implementation of an interface can't write defaults") {
    syntax::parser p{R"(const Shape = interface {
    pub const scaled = fn(&self, by: i32 = 2): i32;
};
impl Shape for Sq {
    pub const scaled = fn(&self, by: i32 = 2): i32 { return by; };
}
)"};
    ghoti::arena   arena;
    ast::AST       ast;
    const auto     errors{p.consume(ast, arena)};
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].get_error() == syntax::error::FN_PARAMETER_HAS_DEFAULT_VALUE);
    CHECK(errors[0].get_message()->contains("calls use the interface's defaults"));
}

TEST_CASE("Default parameter values must be trailing") {
    helpers::test_parser_fail(
        "fn(a: i32 = 1, b: i32): i32 { return a + b; };",
        syntax::diagnostic{"A parameter after one with a default value needs a default value too",
                           syntax::error::FN_PARAMETER_DEFAULT_NOT_TRAILING,
                           std::pair{0UZ, 18UZ}});
}

TEST_CASE("Noreturn function types") {
    helpers::test_parser_fail("fn(a: &noreturn): i32;",
                              syntax::diagnostic{"Explicit `noreturn` type cannot have a modifier",
                                                 syntax::error::ILLEGAL_NORETURN_TYPE_MODIFIER,
                                                 std::pair{0UZ, 6UZ}});

    helpers::test_parser_fail(
        "fn(a: noreturn): i32;",
        syntax::diagnostic{"Function parameter types may not be marked `noreturn`",
                           syntax::error::FN_PARAMETER_IS_NORETURN,
                           std::pair{0UZ, 6UZ}});

    helpers::test_parser_fail("fn(a: A): &noreturn;",
                              syntax::diagnostic{"Explicit `noreturn` type cannot have a modifier",
                                                 syntax::error::ILLEGAL_NORETURN_TYPE_MODIFIER,
                                                 std::pair{0UZ, 10UZ}});
}

TEST_CASE("Illegal type function types") {
    const auto expected_diag = [](usize col) -> syntax::diagnostic {
        return {"Explicit `type` type cannot have a modifier",
                syntax::error::ILLEGAL_TYPE_TYPE_MODIFIER,
                std::pair{0UZ, col}};
    };

    helpers::test_parser_fail("fn(A: &type): i32;", expected_diag(6));
    helpers::test_parser_fail("fn(A: type): &type;", expected_diag(13));
}

TEST_CASE("Non-terminated parameter list") {
    helpers::test_parser_fail(
        "fn(a: A, : i32;",
        syntax::diagnostic{
            "Expected an identifier, found ':'", syntax::error::ILLEGAL_IDENTIFIER, 0, 9});
}

TEST_CASE("'move' must be followed directly by 'fn'") {
    helpers::test_parser_fail("move struct {};",
                              syntax::diagnostic{"'move' may only appear directly before 'fn'",
                                                 syntax::error::ILLEGAL_MOVE_USAGE,
                                                 std::pair{0UZ, 0UZ}});
}

TEST_CASE("Discarded function type parameters") {
    helpers::test_parser_fail(
        "fn(_: i32): i32;",
        syntax::diagnostic{
            "Function type parameter names cannot be discarded; a parameter name is required",
            syntax::error::FN_TYPE_PARAMETER_DISCARDED,
            std::pair{0UZ, 3UZ}});

    helpers::test_parser_fail(
        "fn(a: i32, _: bool): void;",
        syntax::diagnostic{
            "Function type parameter names cannot be discarded; a parameter name is required",
            syntax::error::FN_TYPE_PARAMETER_DISCARDED,
            std::pair{0UZ, 11UZ}});

    helpers::test_parser_fail(
        "let mut f: fn(_: i32): i32;",
        syntax::diagnostic{
            "Function type parameter names cannot be discarded; a parameter name is required",
            syntax::error::FN_TYPE_PARAMETER_DISCARDED,
            std::pair{0UZ, 14UZ}});
}

TEST_CASE("`impl` is only a parameter's or a return type (#619)") {
    helpers::test_parser_fail(
        "let x: impl I = 1;",
        syntax::diagnostic{"`impl` may only be a parameter's or a return type",
                           syntax::error::MISPLACED_IMPL_TYPE,
                           std::pair{0UZ, 7UZ}});
    helpers::test_parser_fail("f(impl a);",
                              syntax::diagnostic{"Expected an expression, found 'impl'",
                                                 syntax::error::MISSING_PREFIX_PARSER,
                                                 std::pair{0UZ, 2UZ}});
}

TEST_CASE("A capture clause lists captures before a body") {
    helpers::test_parser_fail(
        "fn(): i32 |a| ;",
        syntax::diagnostic{
            "A capture clause belongs to a function with a body; expected '{' after it",
            syntax::error::ILLEGAL_CLOSURE_CAPTURE,
            std::pair{0UZ, 14UZ}});
    helpers::test_parser_fail(
        "fn(): i32 |&a = 1| { return 0; };",
        syntax::diagnostic{"A capture given a value copies it, so it can't be `&` or `&mut`; write "
                           "`name = value` or `mut name = value`",
                           syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                           std::pair{0UZ, 14UZ}});
    helpers::test_parser_fail(
        "fn(): i32 | | { return 0; };",
        syntax::diagnostic{"A capture clause lists at least one capture; leave it out instead",
                           syntax::error::ILLEGAL_CLOSURE_CAPTURE,
                           std::pair{0UZ, 10UZ}});
}

} // namespace ghoti::tests
