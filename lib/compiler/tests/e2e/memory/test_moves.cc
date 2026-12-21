#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("`move x` gives the binding's value, for a local, a `let mut` and a parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [8]u64, b: u64 };
        const sum = fn(v: Big): u64 { return v.a[0] + v.a[7] + v.b; };
        const pass = fn(v: Big): Big { return v; };
        const twice = fn(n: i32): i32 { let m = move n; return m * 2; };
        pub const main = fn(): i32 {
            let mut big: Big = .{ .a = @splat(3), .b = 4 };
            let total = sum(move big);
            big = .{ .a = @splat(1), .b = 1 };
            let again = pass(move big);
            let kept = move again;
            let mut x: i32 = 5;
            let y = move x;
            x = 7;
            return @intCast(i32, total + kept.b) + y + x + twice(4);
        };
    )") == 10 + 1 + 5 + 7 + 8);
}

TEST_CASE("A move at compile time leaves the binding's memory undefined") {
    CHECK(helpers::compile_and_run(R"(
        const VALUE = blk: {
            let mut q: i32 = 20;
            let r = move q;
            q = 1;
            break :blk r + q;
        };
        pub const main = fn(): i32 { return VALUE; };
    )") == 21);

    helpers::expect_compile_error(R"(
        const VALUE = blk: {
            let mut q: i32 = 20;
            let at = ^q;
            let r = move q;
            break :blk r + at[0];
        };
        pub const main = fn(): i32 { return VALUE; };
    )");
}

TEST_CASE("A safe build fills a moved-from or undefined local with 0xaa") {
    CHECK(helpers::compile_and_run(R"(
        const take = fn(v: u32): void { _ = v; };
        pub const main = fn(): i32 {
            let mut x: u32 = 7;
            let at = ^x;
            take(move x);
            let mut fresh: u16 = undefined;
            let fresh_at = ^fresh;
            let moved: bool = at[0] == 0xaaaaaaaa;
            let unset: bool = fresh_at[0] == 0xaaaa;
            return @intFromBool(i32, moved) + @intFromBool(i32, unset) * 2;
        };
    )") == 3);
}

} // namespace ghoti::tests
