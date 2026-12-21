#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("top-level comptime block at module level executes at compile time") {
    CHECK(helpers::compile_and_run(R"(
        comptime {
            let expected = 100;
            @assert(expected == 100);
        }

        pub const main = fn(): i32 {
            return 42;
        };
    )") == 42);
}

TEST_CASE("unlabeled comptime block in expression position evaluates to void") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let v: void = comptime {
                let x = 5;
                @assert(x == 5);
            };
            return 0;
        };
    )") == 0);
}

TEST_CASE("labeled comptime block yields break value (blk: comptime { ... })") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r = blk: comptime {
                let a = 40;
                let b = 2;
                break :blk a + b;
            };
            return r;
        };
    )") == 42);
}

TEST_CASE("labeled comptime block yields break value with prefix syntax (comptime blk: { ... })") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r = comptime blk: {
                let a = 100;
                let b = 23;
                break :blk a + b;
            };
            return r;
        };
    )") == 123);
}

TEST_CASE("A comptime block's writes to an outer comptime let mut stay visible") {
    SECTION("a plain write") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                comptime let mut x: i32 = 1;
                comptime { x = 5; }
                return x;
            };
        )") == 5);
    }

    SECTION("a read-modify-write") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                comptime let mut x: i32 = 1;
                comptime { x += 1; x = x + 1; }
                return x;
            };
        )") == 3);
    }

    SECTION("alongside writes outside the block") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                comptime let mut x: i32 = 1;
                x = x + 1;
                comptime { x = x * 10; }
                x = x + 1;
                return x;
            };
        )") == 21);
    }

    SECTION("an aggregate's field") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub a: i32 };
            pub const main = fn(): i32 {
                comptime let mut p = P{ .a = 1 };
                comptime { p.a = 8; }
                return p.a;
            };
        )") == 8);
    }
}

TEST_CASE("labeled comptime block yields an array built by a loop") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): u32 {
            const sq = comptime blk: {
                let mut acc: [4]u32 = @splat(undefined);
                for (0..4) |i| { acc[i] = @as(u32, @intCast(u32, i * i)); }
                break :blk acc;
            };
            let t = comptime blk: { break :blk [_]u32{ 1, 2, 3 }; };
            return sq[3] + sq[2] * 10 + t[1];
        };
    )") == 51);
}

TEST_CASE("labeled comptime block yields a struct") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        pub const main = fn(): i32 {
            const p = comptime blk: {
                let mut q = P{ .a = 1, .b = 2 };
                q.b = 40;
                break :blk q;
            };
            return p.a + p.b + 1;
        };
    )") == 42);
}

TEST_CASE("comptime block returning an array returns it from the function") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(): [3]u8 {
            comptime { return [_]u8{ 4, 5, 6 }; }
        };
        pub const main = fn(): u8 { return pick()[2] * 7; };
    )") == 42);
}

TEST_CASE("comptime block with loops and variable mutation") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let sum = blk: comptime {
                comptime let mut total = 0;
                comptime let mut i = 1;
                while (i <= 10) : (i += 1) {
                    total += i;
                }
                break :blk total;
            };
            return sum;
        };
    )") == 55);
}

TEST_CASE("nested loops inside labeled comptime block breaking to inner loop vs outer label") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let val = outer: comptime {
                comptime let mut total = 0;
                comptime let mut i = 0;
                while (true) {
                    i += 1;
                    comptime let mut j = 0;
                    while (true) {
                        j += 1;
                        if (j == 5) { break; }
                        total += 1;
                    }
                    if (i == 3) { break :outer total; }
                }
                break :outer 0;
            };
            return val;
        };
    )") == 12);
}

TEST_CASE("comptime block non-foldable variable causes compile error") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let mut runtime_x: i32 = 10;
            comptime {
                let y = runtime_x;
            }
            return 0;
        };
    )");
}

TEST_CASE("comptime block compile-time failure via @compileError causes compile error") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            comptime {
                @compileError("compile error from comptime block");
            }
            return 0;
        };
    )");
}

} // namespace ghoti::tests
