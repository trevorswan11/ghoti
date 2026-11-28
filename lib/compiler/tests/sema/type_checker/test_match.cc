#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Mutating a plain match arm capture is always rejected") {
    SECTION("Union field, mutable union") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a => |v| { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 32UZ}});
    }

    SECTION("Union field, const union") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let u = U{ .a = 5 };
                match (u) {
                    .a => |v| { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 32UZ}});
    }

    SECTION("Whole-value (non-union), mutable scrutinee") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: i32 = 1;
                match (x) {
                    1 => |v| { v = 2; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{4UZ, 31UZ}});
    }

    SECTION("Whole-value (non-union), const scrutinee") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let x: i32 = 1;
                match (x) {
                    1 => |v| { v = 2; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{4UZ, 31UZ}});
    }
}

TEST_CASE("Mutating a match arm capture by reference/pointer") {
    SECTION("By mutable reference succeeds") {
        helpers::expect_accepted(R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a => |&mut v| { v = 10; },
                    _ => {},
                };
            };
        )");
    }

    SECTION("By const reference is rejected") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a => |&v| { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant memory through reference",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 33UZ}});
    }

    SECTION("By mutable pointer succeeds") {
        helpers::expect_accepted(R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a => |^mut v| { *v = 10; },
                    _ => {},
                };
            };
        )");
    }

    SECTION("By const pointer is rejected") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a => |^v| { *v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant memory through pointer",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 33UZ}});
    }
}

} // namespace ghoti::tests
