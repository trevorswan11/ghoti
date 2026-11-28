#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Operator type checking") {
    SECTION("Valid binary arithmetic succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(a: i32, b: i32): i32 {
                return a + b;
            };
        )");
    }

    SECTION("Adding booleans fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: bool, b: bool): void {
                let x = a + b;
            };
        )",
            sema::diagnostic{"Operator '+' cannot be applied to types 'bool' and 'bool'",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{2UZ, 28UZ}});
    }

    SECTION("Mismatched numeric types in addition without cast fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32, b: f32): void {
                let x = a + b;
            };
        )",
            sema::diagnostic{"no peer type for 'i32' and 'f32'; convert the integer with "
                             "`@floatFromInt`",
                             sema::error::NO_PEER_TYPE,
                             std::pair{2UZ, 24UZ}});
    }

    SECTION("Comparing two differently-typed integer variables still fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32, b: usize): void {
                _ = a < b;
            };
        )",
            sema::diagnostic{"no peer type for 'i32' and 'usize'; convert one with `@intCast`",
                             sema::error::NO_PEER_TYPE,
                             std::pair{2UZ, 20UZ}});
    }

    SECTION("Logical negation on non-boolean fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32): void {
                let x = !a;
            };
        )",
            sema::diagnostic{"operator '!' expects a 'bool' operand; found 'i32'",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{2UZ, 25UZ}});
    }

    SECTION("Unary negation on unsigned integer fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: u32): void {
                let x = -a;
            };
        )",
            sema::diagnostic{"operator '-' can't negate the unsigned 'u32'; use '-%' to wrap",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{2UZ, 25UZ}});
    }

    SECTION("Bitwise negation on float fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: f32): void {
                let x = ~a;
            };
        )",
            sema::diagnostic{"operator '~' cannot be applied to type 'f32'",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{2UZ, 25UZ}});
    }

    SECTION("Comparing two unions directly fails") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(a: U, b: U): bool {
                return a == b;
            };
        )",
            sema::diagnostic{"Operator '==' cannot be applied to types 'U' and 'U'",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{3UZ, 28UZ}});
    }

    SECTION("Comparing two structs directly fails") {
        helpers::expect_diagnostics(
            R"(
            const S = struct { a: i32 };
            const f = fn(a: S, b: S): bool {
                return a == b;
            };
        )",
            sema::diagnostic{"Operator '==' cannot be applied to types 'S' and 'S'",
                             sema::error::OPERATOR_TYPE_MISMATCH,
                             std::pair{3UZ, 28UZ}});
    }
}

TEST_CASE("Discard statement evaluating expression") {
    helpers::expect_accepted(R"(
        pub const test_fn = fn(): i32 {
            let mut x: i32 = 5;
            _ = x + 10;
            return x;
        };
    )");
}

TEST_CASE("A post-resolution error inside an imported generic's monomorph is attributed to the "
          "defining module") {
    const auto check_attributed{[](std::string_view dep_gh, sema::error expected) {
        const auto found{helpers::analysis_diagnostics(
            R"(import "dep.gh" as dep; pub const main = fn(): i32 { return dep.g(5u32); };)",
            {helpers::mock_file{.path = "dep.gh", .source = dep_gh}})};
        REQUIRE_FALSE(found.errors.empty());
        for (const auto& d : found.errors) {
            CHECK(d.get_error() == expected);
            CHECK(UNWRAP(d.origin()).path.filename() == "dep.gh");
        }
    }};

    SECTION("an operator on mismatched operands") {
        check_attributed(R"(
            pub const g = fn(x: auto): i32 {
                let y: bool = true;
                return @intCast(x % y);
            };
        )",
                         sema::error::OPERATOR_TYPE_MISMATCH);
    }

    SECTION("an assignment of a mismatched value") {
        check_attributed(R"(
            pub const g = fn(x: auto): i32 {
                let mut a: u16 = 0;
                a = x;
                return a;
            };
        )",
                         sema::error::TYPE_MISMATCH);
    }
}

} // namespace ghoti::tests
