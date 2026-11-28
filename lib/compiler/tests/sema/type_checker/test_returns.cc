#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Return statement type checking") {
    SECTION("Valid return in typed function succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): i32 {
                return 42;
            };
        )");
    }

    SECTION("Valid empty return in void function succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): void {
                return;
            };
        )");
    }

    SECTION("Implicit widening return succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(x: u8): u32 {
                return x;
            };
        )");
    }

    SECTION("Returning slice len succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(s: []u8): usize {
                return s.len;
            };
        )");
    }

    SECTION("Returning value from void function fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                return 42;
            };
        )",
            sema::diagnostic{"Return value of type 'comptime_int' is not assignable to function "
                             "return type 'void'",
                             sema::error::RETURN_TYPE_MISMATCH,
                             std::pair{2UZ, 16UZ}});
    }

    SECTION("Returning wrong type from typed function fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): i32 {
                return true;
            };
        )",
            sema::diagnostic{
                "Return value of type 'bool' is not assignable to function return type 'i32' "
                "(conversion from 'bool' to 'i32' maps false/true to 0/1; use @intFromBool for an "
                "explicit conversion)",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{2UZ, 16UZ}});
    }

    SECTION("Conflicting return types in auto function runtime branches fails in Pass 4") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(c: bool): auto {
                if (c) {
                    return 1;
                } else {
                    return true;
                }
            };
        )",
            sema::diagnostic{
                "Return value of type 'bool' is not assignable to function return type 'i32' "
                "(conversion from 'bool' to 'i32' maps false/true to 0/1; use @intFromBool for an "
                "explicit conversion)",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{5UZ, 20UZ}});
    }

    SECTION("Comptime multi-type if branches succeed") {
        helpers::expect_accepted(R"(
            const f = fn(): auto {
                if comptime (true) {
                    return 42;
                } else {
                    return true;
                }
            };
        )");
    }

    SECTION("Unreachable expression in function body succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(x: i32): i32 {
                if (x > 0) {
                    return x;
                }
                unreachable;
            };
        )");
    }

    SECTION("Unreachable assigned to typed variable succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): i32 {
                let x: i32 = unreachable;
                return x;
            };
        )");
    }

    SECTION("Function missing return on code path fails") {
        helpers::expect_diagnostics(
            "const f = fn(): i32 {};",
            sema::diagnostic{
                "Function expecting return type 'i32' does not return a value on all code paths",
                sema::error::RETURN_TYPE_MISMATCH});
    }

    SECTION("Function if-branch missing return on code path fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(cond: bool): i32 {
                if (cond) {
                    return 1;
                }
            };
        )",
            sema::diagnostic{
                "Function expecting return type 'i32' does not return a value on all code paths",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{3UZ, 20UZ}});
    }
}

} // namespace ghoti::tests
