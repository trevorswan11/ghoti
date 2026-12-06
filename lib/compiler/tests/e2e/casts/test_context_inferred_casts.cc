#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("Context-inferred 1-argument casts runtime execution") {
    SECTION("1-arg @intCast in 5 contexts") {
        CHECK(helpers::compile_and_run(R"(
            const Point = struct {
                x: i32,
                y: i32,
            };

            const add = fn(a: i32, b: i32): i32 {
                return a + b;
            };

            const compute = fn(n: usize): i32 {
                let mut a: i32 = @intCast(n);
                a = @intCast(n + 10UZ);

                let pt = Point{
                    .x = @intCast(n),
                    .y = @intCast(n * 2UZ),
                };

                let res: i32 = add(@intCast(n), @intCast(n + 5UZ));
                return a + pt.y + res;
            };

            pub const main = fn(): i32 {
                return compute(5UZ);
            };
        )") == 40);
    }

    SECTION("1-arg @as in return and init") {
        CHECK(helpers::compile_and_run(R"(
            const widen = fn(x: i32): i64 {
                let a: i64 = @as(x);
                return @as(a + 1);
            };

            pub const main = fn(): i32 {
                let r: i64 = widen(41);
                return @intCast(i32, r);
            };
        )") == 42);
    }

    SECTION("1-arg @bitCast in return and init") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut u: u32 = @bitCast(-42i32);
                let mut s: i32 = @bitCast(u);
                return s + 42;
            };
        )") == 0);
    }
}

TEST_CASE("Context-inferred 1-argument @intCast out-of-range traps", "[.panic]") {
    SECTION("1-arg @intCast narrowing overflow traps") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut a: i64 = 3000000000;
                let mut b: i32 = @intCast(a);
                return b;
            };
        )") != 0);
    }

    SECTION("1-arg @intCast negative to unsigned traps") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut a: i32 = -1;
                let mut b: u32 = @intCast(a);
                return @intCast(i32, b);
            };
        )") != 0);
    }
}

TEST_CASE("An `if` arm's inferred cast takes the type the `if` is used as (#861)") {
    // The slice's bounds check opens segments before the `if`
    constexpr std::string_view prelude{R"(
        let n: usize = 2;
        let mut buf: [2]mut u8 = .{ 1, 2 };
        let ms: []mut u8 = buf[0..];
    )"};
    const auto                 run{[&](std::string_view body) {
        return helpers::compile_and_run("pub const main = fn(): i32 {" + std::string{prelude} +
                                        std::string{body} + "};");
    }};

    SECTION("A known condition with a range-checked cast verifies") {
        CHECK(run("return if (true) @intCast(ms.len) else 0;") == 2);
        CHECK(run("return if (false) 0 else @intCast(ms.len);") == 2);
    }

    SECTION("A cast beside an untyped number waits for the result type") {
        CHECK(run("let x: u8 = if (ms.len == 2) @intCast(n) else 0; return x;") == 2);
        CHECK(run("let x: u8 = if (ms.len == 3) 7 else @intCast(n); return x;") == 2);
        CHECK(run("let x: u8 = (if (ms.len == 2) @intCast(n) else 0) + 1; return x;") == 3);
        CHECK(run("return (if (ms.len == 2) @intCast(n) else 0) + 1;") == 3);
    }

    SECTION("The arm's range check still traps") {
        CHECK(run("let x: u8 = if (true) @intCast(ms.len + 300) else 0; return x;") != 0);
    }
}

} // namespace ghoti::tests
