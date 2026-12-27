#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/ast.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("Empty enum") {
    const auto expected_diag = [] -> syntax::diagnostic {
        return {syntax::error::EMPTY_ENUM, std::pair{0UZ, 0UZ}};
    };

    helpers::test_parser_fail("enum {};", expected_diag());
    helpers::test_parser_fail("enum : T {};", expected_diag());
}

TEST_CASE("Illegal underlying type") {
    helpers::test_parser_fail("enum : 4 {A};",
                              syntax::diagnostic{syntax::error::ILLEGAL_EXPLICIT_TYPE, 0, 5});
    helpers::test_parser_fail(R"(enum : "e" {A};)",
                              syntax::diagnostic{syntax::error::ILLEGAL_EXPLICIT_TYPE, 0, 5});
}

TEST_CASE("Empty enum with decl") {
    helpers::test_parser_fail("enum : i64 { const b = fn(&self, a: A): C { c; }; };",
                              syntax::diagnostic{syntax::error::EMPTY_ENUM, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Out of order enum") {
    helpers::test_parser_fail(
        "enum : i64 { A = 2 const b = fn(&self, a: A): C { c; }; B = 2 };",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 62UZ}});
}

TEST_CASE("Illegal struct members") {
    helpers::test_parser_fail(
        "struct { extern let mut foo: bar; };",
        syntax::diagnostic{syntax::error::INVALID_MEMBER, std::pair{0UZ, 9UZ}});

    helpers::test_parser_fail(
        "struct { defer {}; };",
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 9UZ}});
}

TEST_CASE("Illegal union field name") {
    helpers::test_parser_fail("union(enum) { 2: i32 };",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 14});
}

TEST_CASE("Illegal union field type") {
    helpers::test_parser_fail("union(enum) { a: 2 };",
                              syntax::diagnostic{syntax::error::ILLEGAL_EXPLICIT_TYPE, 0, 15});
}

TEST_CASE("Empty union") {
    helpers::test_parser_fail("union(enum) { };",
                              syntax::diagnostic{syntax::error::EMPTY_UNION, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Empty union with decl") {
    helpers::test_parser_fail("union(enum) { const b = fn(&self, a: A): C { c; }; };",
                              syntax::diagnostic{syntax::error::EMPTY_UNION, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Out of order union") {
    helpers::test_parser_fail(
        "union(enum) { a: i32, const b = fn(&self, a: A): C { c; }; b: i32, };",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 65UZ}});
}

TEST_CASE("Illegal modified type literal") {
    const auto expected_diag = [](usize col) -> syntax::diagnostic {
        return {syntax::error::ILLEGAL_MODIFIED_TYPE_LITERAL, std::pair{0UZ, col}};
    };

    helpers::test_parser_fail("const U = &union(enum) { a: i32 };", expected_diag(10UZ));
    helpers::test_parser_fail("const S = ^struct { pub let mut foo = bar; };", expected_diag(10UZ));
    helpers::test_parser_fail("const E = ^enum { a };", expected_diag(10UZ));
    helpers::test_parser_fail("const I = &mut interface { const f = fn(&self): i32; };",
                              expected_diag(10UZ));
    helpers::test_parser_fail("let mut s: ^struct { a: i32 } = undefined;", expected_diag(11UZ));
}

TEST_CASE("Only `@[cfg(...)]` goes on an associated type or constant") {
    helpers::test_parser_fail(
        "const I = interface { @[discardable] Item: type; };",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 37UZ}},
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 49UZ}});
    helpers::test_parser_fail(
        "const I = interface { @[inline(.always)] const N: i32; };",
        syntax::diagnostic{syntax::error::MISPLACED_ATTRIBUTES, std::pair{0UZ, 47UZ}},
        syntax::diagnostic{syntax::error::MISSING_PREFIX_PARSER, std::pair{0UZ, 55UZ}});
}

} // namespace ghoti::tests
