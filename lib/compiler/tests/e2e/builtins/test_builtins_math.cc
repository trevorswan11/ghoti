#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("@min / @max on runtime integers and floats") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 17;
            let mut b: i32 = 25;
            return @min(a, b) + @max(a, b);
        };
    )") == 42);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: f64 = 3.5;
            let mut b: f64 = 41.5;
            return @intFromFloat(i32, @min(a, b)) + @intFromFloat(i32, @max(a, b));
        };
    )") == 44);
}

TEST_CASE("@divTrunc / @divFloor / @rem / @mod match their sign conventions") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = -17;
            let mut b: i32 = 5;
            // divTrunc = -3, divFloor = -4, rem = -2, mod = 3
            return (@divTrunc(a, b) * -10) + (@divFloor(a, b) * -3) + (-@rem(a, b)) + @mod(a, b);
        };
    )") == 30 + 12 + 2 + 3);
}

TEST_CASE("@divExact divides operands that divide evenly") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = -42;
            let mut b: i32 = 6;
            let mut c: u32 = 84u32;
            let mut d: u32 = 4u32;
            return -@divExact(a, b) + @intCast(i32, @divExact(c, d));
        };
    )") == 7 + 21);
}

TEST_CASE("previously compile-time-only integer bit builtins now lower at runtime") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: u32 = 16u32;
            return @intCast(i32, @clz(x)) + @intCast(i32, @ctz(x)) + @intCast(i32, @popCount(x)) + @abs(-9);
        };
    )") == 27 + 4 + 1 + 9);
}

TEST_CASE("@abs of a runtime unsigned value is the value itself") {
    CHECK(helpers::compile_and_run(R"(
        const abs_of = fn(v: auto): @TypeOf(v) { return @abs(v); };
        pub const main = fn(): i32 {
            let mut a: u6 = 38;
            let mut b: u8 = 200;
            let mut c: u32 = 3000000000;
            let mut v: @Vector(2, u8) = .{ 200, 1 };
            a += 0;
            b += 0;
            c += 0;
            v += @splat(0);
            let w = @abs(v);
            if (abs_of(a) != 38 or @abs(b) != 200 or abs_of(c) != 3000000000) return 1;
            return if (w[0] == 200 and w[1] == 1) 42; else 2;
        };
    )") == 42);
}

TEST_CASE("@addWithOverflow / @mulWithOverflow return the wrapped value and the flag") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 6;
            let mut b: i32 = 7;
            let .{ |out|, |of| } = @mulWithOverflow(a, b);
            return if (of) 0; else out;
        };
    )") == 42);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut big: i32 = 2000000000;
            let sum = @addWithOverflow(big, big);
            if (@TypeOf(sum) != struct { i32, bool }) return 1;
            return if (sum.1 and sum.0 == big +% big) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("layout and target queries take the integer type of their use site") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = -16;
            const small: u8 = @sizeOf(u64);
            const signed: i8 = @bitSizeOf(u16) - 20;
            const ptr: u16 = @targetPtrBits() / 8;
            return a + @alignOf(u32) + @intCast(i32, small) + signed + @intCast(i32, ptr);
        };
    )") == -16 + 4 + 8 - 4 + 8);
}

TEST_CASE("math builtins still constant-fold") {
    CHECK(helpers::compile_and_run(R"(
        const A = @min(50, 8);
        const B = @divFloor(-7, 2);
        const C = @mod(-7, 2);
        const D = @divExact(-12, 4);
        pub const main = fn(): i32 { return A + (-B) * 9 + C - D; };
    )") == 8 + 36 + 1 + 3);
}

TEST_CASE("@byteSwap reverses the bytes of integers and integer vectors") {
    CHECK(helpers::compile_and_run(R"(
        const folded = @byteSwap(@as(u32, 0x11223344));
        pub const main = fn(): i32 {
            let mut a: u32 = 0x11223344;
            let mut b: i16 = -2;
            let mut c: u24 = 0x123456;
            let mut d: u8 = 0xab;
            let mut e: u128 = 0x0102030405060708090a0b0c0d0e0f10;
            let mut v: @Vector(2, u16) = .{ 0x1234, 0xabcd };
            if (folded != 0x44332211 or @byteSwap(a) != 0x44332211) { return 1; }
            if (@byteSwap(b) != @bitCast(i16, @as(u16, 0xfeff))) { return 2; }
            if (@byteSwap(c) != 0x563412 or @byteSwap(@as(u24, 0x123456)) != 0x563412) { return 3; }
            if (@byteSwap(d) != 0xab) { return 4; }
            if (@byteSwap(e) != 0x100f0e0d0c0b0a090807060504030201) { return 5; }
            let s = @byteSwap(v);
            if (s[0] != 0x3412 or s[1] != 0xcdab) { return 6; }
            if (@byteSwap(@byteSwap(a)) != a) { return 7; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@byteSwap rejects operands without whole bytes") {
    helpers::expect_compile_error(
        "pub const main = fn(): i32 { let mut x: u12 = 1; _ = @byteSwap(x); return 0; };");
    helpers::expect_compile_error("pub const main = fn(): i32 { _ = @byteSwap(1); return 0; };");
    helpers::expect_compile_error(
        "pub const main = fn(): i32 { let mut x: f32 = 1.0; _ = @byteSwap(x); return 0; };");
}

TEST_CASE("@bitReverse reverses the bits of integers and integer vectors") {
    CHECK(helpers::compile_and_run(R"(
        const folded = @bitReverse(@as(u8, 0b0000_0110));
        const wide = @bitReverse(@as(u256, 1));
        pub const main = fn(): i32 {
            let mut a: u32 = 0x00000001;
            let mut b: i8 = -2;
            let mut c: u12 = 0x001;
            let mut d: u1 = 1;
            let mut e: u128 = 0x1;
            let mut f: u7 = 0b0000011;
            let mut v: @Vector(2, u16) = .{ 0x0001, 0x8000 };
            if (folded != 0b0110_0000 or @bitReverse(a) != 0x80000000) { return 1; }
            if (@bitReverse(b) != 0x7f) { return 2; }
            if (@bitReverse(c) != 0x800 or @bitReverse(@as(u12, 0x001)) != 0x800) { return 3; }
            if (@bitReverse(d) != 1) { return 4; }
            if (@bitReverse(e) != 0x80000000000000000000000000000000) { return 5; }
            if (@bitReverse(f) != 0b1100000) { return 6; }
            let s = @bitReverse(v);
            if (s[0] != 0x8000 or s[1] != 0x0001) { return 7; }
            if (@bitReverse(@bitReverse(a)) != a) { return 8; }
            if (wide != @as(u256, 1) << 255) { return 9; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@bitReverse rejects operands without a known integer width") {
    helpers::expect_compile_error("pub const main = fn(): i32 { _ = @bitReverse(1); return 0; };");
    helpers::expect_compile_error(
        "pub const main = fn(): i32 { let mut x: f32 = 1.0; _ = @bitReverse(x); return 0; };");
    helpers::expect_compile_error(
        "pub const main = fn(): i32 { let mut x: bool = true; _ = @bitReverse(x); return 0; };");
}

TEST_CASE("A math builtin of an undefined operand is undefined, and a wrong operand is an error") {
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): i32 {
            const x: u16 = undefined;
            const y = @byteSwap(x);
            const z = @popCount(x);
            const a = @abs(@as(i32, undefined));
            const m = @min(@as(i32, 3), @as(i32, undefined));
            return 4;
        };
        const v = t();
        pub const main = fn(): i32 { return v; };
    )") == 4);
    CHECK(helpers::raised("const n = @clz(1 << 40); const f = fn(): i32 { return n; };",
                          sema::error::LITERAL_OUT_OF_RANGE));
    CHECK(helpers::raised("const f = fn(): void { const r = @sqrt(true); };",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
