#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("labeled `loop` as a decl initializer yields the break value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut i: i32 = 0;
            let r = outer: loop {
                i += 1;
                if (i == 5) { break :outer i * 10; }
            };
            return r;
        };
    )") == 50);
}

TEST_CASE("labeled `loop` in `return` position yields the break value") {
    CHECK(helpers::compile_and_run(R"(
        const first_multiple = fn(n: i32): i32 {
            let mut i: i32 = 1;
            return scan: loop {
                if (i * n > 20) { break :scan i * n; }
                i += 1;
            };
        };

        pub const main = fn(): i32 {
            return first_multiple(7);  // 7,14,21 -> 21
        };
    )") == 21);
}

TEST_CASE("labeled block as a decl initializer yields the break value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r = blk: {
                let a = 40;
                let b = 2;
                break :blk a + b;
            };
            return r;
        };
    )") == 42);
}

TEST_CASE("labeled loop yielding a struct value") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = struct { a: i32, b: i32 };

        pub const main = fn(): i32 {
            let mut i: i32 = 0;
            let p = outer: loop {
                i += 1;
                if (i == 3) { break :outer Pair{ .a = 30, .b = 12 }; }
            };
            return p.a + p.b;
        };
    )") == 42);
}

TEST_CASE("`defer` in an enclosing scope runs exactly once when `return`ing a labeled block") {
    CHECK(helpers::compile_and_run(R"(
        const run = fn(log: ^mut i32): i32 {
            defer *log = *log + 1;
            return blk: {
                let mut acc: i32 = 0;
                acc += 1;
                break :blk acc;
            };
        };
        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            _ = run(^mut log);
            return log;
        };
    )") == 1);
}

TEST_CASE("`defer` in an enclosing scope runs exactly once when breaking a labeled loop used as "
          "a `return` value") {
    CHECK(helpers::compile_and_run(R"(
        const run = fn(log: ^mut i32): i32 {
            defer *log = *log + 1;
            let mut i: i32 = 0;
            return outer: loop {
                i += 1;
                if (i == 3) { break :outer i * 10; }
            };
        };
        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            let v = run(^mut log);
            return v + log * 10;
        };
    )") == 40);
}

TEST_CASE("nested labeled loops break to the outer label with a value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 0;
            let found = outer: loop {
                x += 1;
                let mut y: i32 = 0;
                inner: loop {
                    y += 1;
                    if (x * y == 42) { break :outer x * 100 + y; }
                    if (y == 10) { break :inner; }
                };
                if (x == 10) { break :outer 0 - 1; }
            };
            return found - 600;
        };
    )") == 7);
}

TEST_CASE("labeled block values are re-typed per generic instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const widen = fn(value: auto): u64 {
            let a = blk: {
                break :blk value;
            };
            return @intCast(u64, a);
        };
        const magnitude = fn(value: auto): u64 {
            const info = @typeInfo(@TypeOf(value)).int;
            const Unsigned = @Int(.unsigned, info.bits);
            let a: Unsigned = blk: {
                if comptime (info.signedness == .signed) {
                    let bits = @bitCast(Unsigned, value);
                    break :blk if (value < 0) 0 -% bits else bits;
                } else {
                    break :blk value;
                }
            };
            return @intCast(u64, a);
        };
        pub const main = fn(): i32 {
            let w = widen(1u8) + widen(20u32) + widen(300u64);
            let m = magnitude(-5i8) + magnitude(40u16) + magnitude(-500i64);
            return @intCast(i32, w + m) - 800;
        };
    )") == 66);
}

TEST_CASE("labeled loop values are re-typed per generic instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const first_over = fn(limit: auto): u64 {
            let mut i: @TypeOf(limit) = 0;
            let found = search: loop {
                i += 1;
                if (i > limit) { break :search i; }
            };
            return @intCast(u64, found);
        };
        pub const main = fn(): i32 {
            return @intCast(i32, first_over(3u8) + first_over(1000u32)) - 1000;
        };
    )") == 5);
}

TEST_CASE("labeled loops with an `else` value are match arms and arguments") {
    CHECK(helpers::compile_and_run(R"(
        const has = fn(set: []u8, x: u8, k: u8): bool {
            return match (k) {
                0 => false,
                1 => found: for (set) |v| {
                    if (v == x) break :found true;
                } else false,
                _ => scan: while (k > 100) {
                    break :scan true;
                } else false,
            };
        };
        const id = fn(n: i32): i32 { return n; };
        pub const main = fn(): i32 {
            let n = id(sum: for ([_]i32{ 1, 2, 3 }) |v| {
                if (v == 9) break :sum 0;
            } else 40);
            let hits = @intFromBool(i32, has("abc", 'b', 1)) +
                @intFromBool(i32, has("abc", 'z', 1)) +
                @intFromBool(i32, has("abc", 'a', 2));
            return n + hits + 1;
        };
    )") == 42);
}

TEST_CASE("a labeled block breaking untyped literals takes the type of its sibling match arms") {
    constexpr std::string_view defs{R"(
        const E = enum { a, b, c };
        const P = struct { x: i32, y: i32 };
        const pick = fn(n: i32): E { return if (n > 0) .c else .a; };
        const make = fn(n: i32): P { return .{ .x = n, .y = n }; };
        const lit = fn(x: i32): E {
            return match (x) {
                1 => blk: {
                    let mut unused: i32 = 0;
                    unused += 1;
                    break :blk .b;
                },
                |n| => pick(n),
            };
        };
        const nested = fn(x: i32): E {
            return match (x) {
                1 => outer: { break :outer inner: { break :inner .b; }; },
                _ => pick(x),
            };
        };
        const anon = fn(x: i32): P {
            return match (x) {
                1 => blk: { break :blk .{ .x = 3, .y = 4 }; },
                _ => make(x),
            };
        };
        const via_if = fn(x: i32): E { return if (x == 1) blk: { break :blk .b; } else pick(x); };
        const t = fn(): i32 {
            let mut n: i32 = 0;
            if (lit(1) == .b) { n += 1; }
            if (nested(1) == .b) { n += 2; }
            const p = anon(1);
            n += p.x * p.y;
            if (via_if(1) == .b) { n += 20; }
            return n;
        };
    )"};
    CHECK(helpers::compile_and_run(
              fmt::format("{}\npub const main = fn(): i32 {{ return t(); }};", defs)) == 35);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}\npub const main = fn(): i32 {{ return comptime t(); }};", defs)) == 35);
}

TEST_CASE("A labeled block's end is reached as well as its breaks") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut y: i32 = 0;
            a: { if (y == 0) { break :a; } y = 50; }
            b: { if (y == 1) { break :b; } y += 7; }
            let mut i: i32 = 0;
            while (i < 3) {
                c: { if (i == 1) { break :c; } y += 1; }
                i += 1;
            }
            return y;
        };
    )") == 9);
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let mut y: i32 = 0;
            y += 1;
            let x: i32 = a: { if (y == 1) { break :a 5; } };
            return x;
        };
    )",
                          sema::error::NO_PEER_TYPE));
}

} // namespace ghoti::tests
