#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("signed overflow of +, -, * traps at runtime", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 2000000000;
            let mut b: i32 = 2000000000;
            return a + b;
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 100000;
            let mut b: i32 = 100000;
            return a * b;
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i8 = 100;
            let mut b: i8 = 100;
            return @as(i32, a + b);
        };
    )") != 0);
}

TEST_CASE("unsigned overflow of +, -, * traps at runtime", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(x: u8, y: u8): u8 { return x + y; };
        pub const main = fn(): i32 { return add(200, 100); };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        const sub = fn(x: u32, y: u32): u32 { return x - y; };
        pub const main = fn(): i32 { return @intCast(i32, sub(1, 2)); };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        const mul = fn(x: u16, y: u16): u16 { return x * y; };
        pub const main = fn(): i32 { return @intCast(i32, mul(300, 300)); };
    )") != 0);
}

TEST_CASE("unsigned arithmetic that stays in range doesn't trap") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(x: u8, y: u8): u8 { return x + y; };
        const sub = fn(x: u8, y: u8): u8 { return x - y; };
        const wrap = fn(x: u8, y: u8): u8 { return x +% y; };
        pub const main = fn(): i32 {
            return @as(i32, add(200, 55)) - @as(i32, sub(9, 4)) + @as(i32, wrap(250, 10));
        };
    )") == 255 - 5 + 4);
}

TEST_CASE("negating INT_MIN traps", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 2147483647;
            let mut lo: i32 = -a - 1;   // i32 minimum
            return -lo;
        };
    )") != 0);
}

TEST_CASE("integer division and remainder by zero trap (signed and unsigned)", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: i32 = 5; let mut b: i32 = 0; return a / b; };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: i32 = 5; let mut b: i32 = 0; return a % b; };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: u32 = 5u32; let mut b: u32 = 0u32; return @intCast(i32, a / b); };
    )") != 0);
}

TEST_CASE("INT_MIN / -1 traps", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i8 = -128;
            let mut b: i8 = -1;
            return @as(i32, a / b);
        };
    )") != 0);
}

TEST_CASE("@divExact traps on a remainder (signed and unsigned)", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: i32 = -7; let mut b: i32 = 2; return @divExact(a, b); };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: u32 = 7u32; let mut b: u32 = 2u32; return @intCast(i32, @divExact(a, b)); };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut a: i32 = 6; let mut b: i32 = 0; return @divExact(a, b); };
    )") != 0);
}

TEST_CASE("out-of-range shift amount traps", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut x: i32 = 1; let mut s: i32 = 40; return x << s; };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let mut x: i32 = 256; let mut s: i32 = 64; return x >> s; };
    )") != 0);
}

TEST_CASE("well-formed arithmetic is unaffected by the safety checks") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 100;
            let mut b: i32 = 7;
            let mut s: i32 = 3;
            return (a * b) / (b - 2) + (a % b) - (a << s) / 100 - (-b);   // 700/5 + 2 - 8 - (-7)
        };
    )") == ((700 / 5) + 2 - 8 + 7));
}

TEST_CASE("unsigned +%, -%, *% wrap without trapping") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut d: u16 = 65535;
            let mut e: u16 = 10;
            d = d +% e;                // wraps to 9
            let mut m: u16 = 30000;
            m = m *% 3;                // wraps
            return @as(i32, d);
        };
    )") == 9);
}

} // namespace ghoti::tests
