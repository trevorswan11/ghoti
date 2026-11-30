#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

auto run_with_builtins(std::string_view source) -> void {
    if (const auto missing{helpers::missing_builtins(source)}; !missing.empty()) {
        SKIP(fmt::format("needs compiler_rt: {}", fmt::join(missing, ", ")));
    }
    CHECK(helpers::compile_and_run(source) == 0);
}

} // namespace

TEST_CASE("untyped math builtins fold in f128 and round where they land") {
    // The f128 kernels round to these, which are also mpmath's results rounded to nearest
    CHECK(helpers::compile_and_run(R"(
        const e: f64 = @exp(1.0);
        const root: f64 = @sqrt(2.0);
        const sine: f32 = @sin(0.1);
        const ln10: f64 = @log(10.0);
        pub const main = fn(): i32 {
            if (@bitCast(u64, e) != 0x4005bf0a8b145769u64) { return 1; }
            if (@bitCast(u64, root) != 0x3ff6a09e667f3bcdu64) { return 2; }
            if (@bitCast(u32, sine) != 0x3dcc7576u32) { return 3; }
            if (@bitCast(u64, ln10) != 0x40026bb1bbb55516u64) { return 4; }
            if (@log2(1024.0) != 10.0 or @log10(1000.0) != 3.0 or @exp2(-3.0) != 0.125) {
                return 5;
            }
            if (@floor(-2.5) != -3.0 or @ceil(-2.5) != -2.0 or @floor(7.0) != 7.0) { return 6; }
            if (@cos(0.0) != 1.0 or @tan(0.0) != 0.0) { return 7; }
            if (@trunc(-2.5) != -2.0 or @trunc(2.7) != 2.0 or @trunc(-0.5) != 0.0) { return 8; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`@trunc` rounds toward zero at runtime, in scalars and vectors") {
    CHECK(helpers::compile_and_run(R"(
        let mut neg: f64 = -2.75;
        let mut pos: f32 = 9.99f32;
        let mut tiny: f64 = -0.25;
        let mut huge: f64 = 1.0e300;
        let mut v: @Vector(4, f32) = .{ -1.5f32, 1.5f32, -0.0f32, 3.0f32 };
        pub const main = fn(): i32 {
            if (@trunc(neg) != -2.0) { return 1; }
            if (@trunc(pos) != 9.0f32) { return 2; }
            // Toward zero keeps the sign, so `-0.25` becomes `-0.0`
            let z = @trunc(tiny);
            if (z != 0.0 or @bitCast(u64, z) != 0x8000000000000000u64) { return 3; }
            if (@trunc(huge) != huge) { return 4; }
            let t = @trunc(v);
            if (t[0] != -1.0f32 or t[1] != 1.0f32 or t[3] != 3.0f32) { return 5; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("an untyped math result rounds like any untyped float") {
    // Both are the f128 result rounded to f32, as in Zig
    CHECK(helpers::compile_and_run(R"(
        const untyped = @sin(0.1);
        const later: f32 = untyped;
        const direct: f32 = @sin(0.1);
        pub const main = fn(): i32 {
            if (@TypeOf(untyped) != @TypeOf(0.1)) { return 1; }
            if (@bitCast(u32, later) != @bitCast(u32, direct)) { return 2; }
            let passed: f32 = untyped;
            if (@bitCast(u32, passed) != 0x3dcc7576u32) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("a math builtin keeps its operand's float type") {
    helpers::expect_accepted(R"(
        pub const f = fn(a: f32, b: f64, c: f16, d: f128): void {
            let x: f32 = @sin(a);
            let y: f64 = @log(b);
            let z: f16 = @sqrt(c);
            let w: f128 = @floor(d);
            _ = x; _ = y; _ = z; _ = w;
        };
    )");
}

TEST_CASE("math builtins reject integers, types, and results past the range") {
    helpers::expect_diagnostics(R"(
        pub const f = fn(n: i32): void {
            let x = @sqrt(n);
        };
    )",
                                sema::diagnostic{"'@sqrt' operand must be a float; found 'i32'; "
                                                 "convert it with `@floatFromInt`",
                                                 sema::error::TYPE_MISMATCH,
                                                 std::pair{2UZ, 26UZ}});
    helpers::expect_compile_error("pub const main = fn(): i32 { let x = @sin(f32); return 0; };");
    helpers::expect_compile_error("pub const main = fn(): i32 { let b = @exp(true); return 0; };");

    // An untyped result past the binding's range and a pole are both values
    CHECK(helpers::compile_and_run(R"(
        const big: f64 = @exp(1000.0);
        const pole: f64 = @log(0.0);
        pub const main = fn(): i32 {
            if (@bitCast(u64, big) != 0x7ff0000000000000) { return 1; }
            return if (pole < -1.0e308) 0 else 2;
        };
    )") == 0);
}

TEST_CASE("a folded math result past its type's range is an infinity") {
    CHECK(helpers::compile_and_run(R"(
        const untyped = @exp(1.0e5);
        const as_f64: f64 = untyped;
        const typed = @exp(@as(f32, 100.0));
        const product = @as(f64, 1e300) * 1e300;
        pub const main = fn(): i32 {
            if (@bitCast(u64, as_f64) != 0x7ff0000000000000u64) { return 1; }
            if (@bitCast(u32, typed) != 0x7f800000u32) { return 2; }
            if (@bitCast(u64, product) != 0x7ff0000000000000u64) { return 3; }
            if (@exp2(@as(f64, -2000.0)) != 0.0) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("runtime math calls the target's routines, never LLVM's foldable intrinsics") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        pub const g = fn(q: f128): f128 { return @exp(q); };
        pub const f = fn(a: f32, b: f64, h: f16): f64 {
            let s = @sin(a);
            let r = @sqrt(b);
            let l = @log10(h);
            return @floatCast(f64, s) + r + @floatCast(f64, l);
        };
    )")};
    auto              llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    const auto        ir{helpers::ir_text(*llvm_mod)};
    // compiler_rt's own names, which no libc linked in can replace with its own routine
    CHECK(ir.contains("@__ghoti_sin_f32("));
    CHECK(ir.contains("llvm.sqrt.f64"));
    CHECK(ir.contains("@__ghoti_log10_f32(")); // f16 goes through the f32 routine
    CHECK(ir.contains("@__ghoti_exp_f128("));
    CHECK_FALSE(ir.contains("@sinf("));
    CHECK_FALSE(ir.contains("llvm.sin"));
    CHECK(ir.contains("nobuiltin"));
}

TEST_CASE("runtime math matches compile-time math") {
    // A typed fold runs compiler_rt's kernel, so it is the call's result to the bit (#456)
    run_with_builtins(R"(
        let mut one: f64 = 1.0;
        let mut tenth: f32 = 0.1f32;
        let mut two: f64 = 2.0;
        let mut big: f32 = @bitCast(f32, 0x61ac20b0u32);
        let mut x: f80 = 0.75;
        let mut q: f128 = 3.0;
        pub const main = fn(): i32 {
            if (@exp(one) != @exp(@as(f64, 1.0))) { return 1; }
            if (@sin(tenth) != @sin(0.1f32)) { return 2; }
            if (@tan(big) != @tan(@bitCast(f32, 0x61ac20b0u32))) { return 6; }
            if (@cos(x) != @cos(@as(f80, 0.75)) or @log(q) != @log(@as(f128, 3.0))) { return 7; }
            if (@sqrt(two) != @sqrt(2.0)) { return 3; }
            if (@floor(-two) != -2.0 or @ceil(tenth) != 1.0f32) { return 4; }
            if (@log2(two) != 1.0 or @exp2(two) != 4.0) { return 5; }
            return 0;
        };
    )");
}

} // namespace ghoti::tests
