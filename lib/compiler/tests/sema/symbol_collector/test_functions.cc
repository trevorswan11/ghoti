#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "helpers/uir.hh"

namespace ghoti::tests {

TEST_CASE("Comptime function declaration") {
    helpers::expect_lowers("pub const work = fn(): i32 { return 1; };");
}

TEST_CASE("Defer statements respect identifier collection rules") {
    helpers::expect_diagnostics(
        "pub const main = fn(args: [][:0]u8): i32 { defer { let mut main: i32 = undefined; } };",
        sema::diagnostic{"Attempt to shadow identifier 'main'; previous declaration here: 1:11",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 59UZ}});
}

TEST_CASE("Function basic param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(f: bool): void {};",
        sema::diagnostic{"Attempt to shadow identifier 'f'; previous declaration here: 1:7",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 13UZ}});
}

TEST_CASE("Module-scope-only modifiers are rejected on a function-local declaration") {
    helpers::expect_diagnostics(
        "const f = fn(): void { pub let x = 5; };",
        sema::diagnostic{"Modifier 'pub' cannot be used on a declaration local to a function",
                         sema::error::ILLEGAL_LOCAL_DECL_MODIFIER,
                         std::pair{0UZ, 23UZ}});

    helpers::expect_diagnostics(
        "const f = fn(): void { weak extern let g: i32; };",
        sema::diagnostic{
            "Modifiers 'extern', 'weak' cannot be used on a declaration local to a function",
            sema::error::ILLEGAL_LOCAL_DECL_MODIFIER,
            std::pair{0UZ, 23UZ}});
}

TEST_CASE("Aggregate static members keep their visibility modifier inside a type constructor") {
    helpers::expect_lowers(R"(
        const Make = fn(): type {
            return struct {
                item: i32,
                pub const of = fn(v: i32): @This() { return .{ .item = v }; };
            };
        };
)");
}

TEST_CASE("Function self param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(f): void {};",
        sema::diagnostic{"Attempt to shadow identifier 'f'; previous declaration here: 1:7",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 13UZ}});
}

TEST_CASE("Function local param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(a, a: bool): void {};",
        sema::diagnostic{"Redeclaration of symbol 'a'; previous declaration here: 1:14",
                         sema::error::IDENTIFIER_REDECLARATION,
                         std::pair{0UZ, 16UZ}});
}

TEST_CASE("Function block shadowing") {
    helpers::expect_diagnostics(
        "const f = fn(): void { let mut f = 3; };",
        sema::diagnostic{"Attempt to shadow identifier 'f'; previous declaration here: 1:7",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 31UZ}});
}

} // namespace ghoti::tests
