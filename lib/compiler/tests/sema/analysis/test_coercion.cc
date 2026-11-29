#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("comptime-fits coercion diagnostics in type checker (D3)") {
    SECTION("comptime integer out of range in const decl reports LITERAL_OUT_OF_RANGE") {
        helpers::expect_diagnostics(
            R"(
            const OVER: usize = 400;
            const f = fn(): void {
                const bad: u8 = OVER;
            };
        )",
            sema::diagnostic{"integer value 400 is out of range for type 'u8'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{3UZ, 32UZ}});
    }

    SECTION("comptime integer out of range in var decl reports LITERAL_OUT_OF_RANGE") {
        helpers::expect_diagnostics(
            R"(
            const OVER: usize = 400;
            const f = fn(): void {
                let mut bad: u8 = OVER;
            };
        )",
            sema::diagnostic{"integer value 400 is out of range for type 'u8'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{3UZ, 34UZ}});
    }

    SECTION("comptime negative integer into unsigned reports LITERAL_OUT_OF_RANGE") {
        helpers::expect_diagnostics(
            R"(
            const NEG: i32 = -5;
            const f = fn(): void {
                const bad: u32 = NEG;
            };
        )",
            sema::diagnostic{"integer value -5 is out of range for type 'u32'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{3UZ, 33UZ}});
    }

    SECTION("comptime integer out of range in call argument reports LITERAL_OUT_OF_RANGE") {
        helpers::expect_diagnostics(
            R"(
            const OVER: usize = 400;
            const take_u8 = fn(x: u8): void {};
            const f = fn(): void {
                take_u8(OVER);
            };
        )",
            sema::diagnostic{"integer value 400 is out of range for type 'u8'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{4UZ, 24UZ}});
    }

    SECTION("Runtime variable narrowing fails with TYPE_MISMATCH") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: usize = 200;
                let mut n: u8 = x;
            };
        )",
            sema::diagnostic{
                "Type mismatch in store: cannot assign 'usize' to 'u8' (narrowing conversion from "
                "'usize' to 'u8' may truncate high bits; use @intCast for a checked conversion or "
                "@truncate to discard high bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 32UZ}});
    }

    SECTION("Runtime variable sign mismatch fails with TYPE_MISMATCH") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: i32 = 42;
                let mut n: u32 = x;
            };
        )",
            sema::diagnostic{
                "Type mismatch in store: cannot assign 'i32' to 'u32' (conversion from 'i32' to "
                "'u32' changes signedness and may change the represented value; use @intCast for a "
                "checked conversion or @bitCast to reinterpret the bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 33UZ}});
    }
}

TEST_CASE("compile-time floats past their type's range round to infinity or zero, as in Zig") {
    CHECK(helpers::compile_and_run(R"(
        const BIG = 1e300;
        const g = fn(x: f16): f16 { return x; };
        pub const main = fn(): i32 {
            let a: f32 = 1e39;
            if (@bitCast(u32, a) != 0x7f800000) { return 1; }
            let b: f32 = -1e39;
            if (@bitCast(u32, b) != 0xff800000) { return 2; }
            let c = 1e39f32;
            if (@bitCast(u32, c) != 0x7f800000) { return 3; }
            if (@bitCast(u16, g(70000.0)) != 0x7c00) { return 4; }
            const d: f32 = BIG;
            if (@bitCast(u32, d) != 0x7f800000) { return 5; }
            let e: f16 = BIG * 2.0;
            if (@bitCast(u16, e) != 0x7c00) { return 6; }
            let h = @as(f32, BIG);
            if (@bitCast(u32, h) != 0x7f800000) { return 7; }
            let i = @floatFromInt(f16, 100000);
            if (@bitCast(u16, i) != 0x7c00) { return 8; }
            let tiny: f32 = 1e-50;
            if (@bitCast(u32, tiny) != 0) { return 9; }
            let huge: f32 = 1e5000;
            if (@bitCast(u32, huge) != 0x7f800000) { return 10; }
            let gone: f64 = 0x1p-20000;
            if (@bitCast(u64, gone) != 0) { return 11; }
            let long: f64 = 1.111111111111111111111111111111e99999;
            if (@bitCast(u64, long) != 0x7ff0000000000000) { return 12; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("compile-time integers past a float type's range are rejected") {
    SECTION("an integer literal past f16's range") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let bad: f16 = 65520;
            };
        )",
            sema::diagnostic{"literal is out of range for type 'f16'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{2UZ, 31UZ}});
    }

    SECTION("an integer constant past a float binding's range") {
        helpers::expect_diagnostics(
            R"(
            const BIG = 340282366920938463463374607431768211455;
            const f = fn(): void {
                const bad: f16 = BIG;
            };
        )",
            sema::diagnostic{"literal is out of range for type 'f16'",
                             sema::error::LITERAL_OUT_OF_RANGE,
                             std::pair{3UZ, 33UZ}});
    }
}

} // namespace ghoti::tests
