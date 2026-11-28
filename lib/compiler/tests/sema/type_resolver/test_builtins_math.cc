#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Well-formed integer / float builtins resolve") {
    helpers::expect_accepted(R"(
        const f = fn(a: i32, b: i32): i32 { return @min(a, b) + @max(a, b); };
        const g = fn(a: f64, b: f64): f64 { return @min(a, b); };
        const h = fn(a: i32, b: i32): i32 {
            return @divTrunc(a, b) + @divFloor(a, b) + @divExact(a, b) + @rem(a, b) + @mod(a, b);
        };
        const k = fn(a: u32, b: u32): bool {
            let mut out: u32 = 0u32;
            return @addWithOverflow(a, b, &mut out);
        };
        const p = fn(a: u32, b: u32): bool {
            let mut out: u32 = 0u32;
            return @mulWithOverflow(a, b, ^mut out); // a `^mut T` pointer is also accepted
        };
    )");
}

TEST_CASE("@min / @max reject operands with no peer type") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: i32, b: u64): i32 {
    return @min(a, b);
};
)",
        sema::diagnostic{"'@min': no peer type for 'i32' and 'u64'; convert one with `@intCast`",
                         sema::error::NO_PEER_TYPE,
                         std::pair{2UZ, 16UZ}});
}

TEST_CASE("@divTrunc rejects floating-point operands") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: f64, b: f64): f64 {
    return @divTrunc(a, b);
};
)",
        sema::diagnostic{"'@divTrunc' expects two integer operands; found 'f64' and 'f64'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{2UZ, 21UZ}});
}

TEST_CASE("@addWithOverflow rejects a by-value result argument") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: i32, b: i32): bool {
    let mut out: i32 = 0;
    return @addWithOverflow(a, b, out);
};
)",
        sema::diagnostic{"'@addWithOverflow' expects its third argument to be a '&mut i32' result "
                         "reference; found 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{3UZ, 34UZ}});
}

TEST_CASE("Compile-time division / modulo by zero is an error") {
    helpers::expect_diagnostics(
        "const bad = @divTrunc(10, 0);",
        sema::diagnostic{"Division by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});

    helpers::expect_diagnostics(
        "const bad = @mod(10, 0);",
        sema::diagnostic{"Modulo by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 16UZ}});

    helpers::expect_diagnostics(
        "const bad = @divExact(10, 0);",
        sema::diagnostic{"Division by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
}

TEST_CASE("Compile-time @divExact with a remainder is an error") {
    helpers::expect_diagnostics(
        "const bad = @divExact(-7, 2);",
        sema::diagnostic{"Exact division produced a remainder in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
    helpers::expect_diagnostics(
        "const bad = @divExact(7u8, 2u8);",
        sema::diagnostic{"Exact division produced a remainder in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
}

TEST_CASE("@divExact rejects floating-point operands") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: f64, b: f64): f64 {
    return @divExact(a, b);
};
)",
        sema::diagnostic{"'@divExact' expects two integer operands; found 'f64' and 'f64'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{2UZ, 21UZ}});
}

} // namespace ghoti::tests
