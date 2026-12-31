#include <string>

#include <catch2/catch_test_macros.hpp>

#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("An address into a local const names one place, however often it's used") {
    CHECK(helpers::compile_and_run(R"(
        const same = fn(a: ^u32, b: ^u32): bool { return @intFromPtr(a) == @intFromPtr(b); };

        pub const main = fn(): i32 {
            const arr = [_]u32{ 10, 20, 30, 40, 50 };
            const p0: ^u32 = ^arr[0];
            const p2: ^u32 = ^arr[2];
            if (!same(p0, p0)) return 1;
            if (@intFromPtr(p2) - @intFromPtr(p0) != 2 * @sizeOf(u32)) return 2;
            if (*p2 != 30) return 3;
            return 0;
        };
    )") == 0);
}

TEST_CASE("An address of a local const struct's field points into the struct") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = struct { a: u32, b: u32 };

        pub const main = fn(): i32 {
            const pair = Pair{ .a = 1, .b = 2 };
            const whole: ^Pair = ^pair;
            const second: ^u32 = ^pair.b;
            if (@intFromPtr(second) - @intFromPtr(whole) != @sizeOf(u32)) return 1;
            return @intCast(i32, *second);
        };
    )") == 2);
}

TEST_CASE("A const can't hold the address of a runtime local, and offers `let`") {
    constexpr std::string_view source{R"(pub const main = fn(): i32 {
    let arr = [_]u32{ 10, 20, 30 };
    const first: ^u32 = ^arr[0];
    return @intCast(i32, *first);
};
)"};
    mod::memory_loader         loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_MUT_NOT_FOLDABLE);
    const auto fixes{found.errors[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    CHECK(fixes[0].edits[0].replacement == "let");
    CHECK(fixes[0].edits[0].span.start.line == 2);
    CHECK(fixes[0].edits[0].span.start.column == 4);
}

TEST_CASE("What is borrowed of a local const outlives the function that declares it") {
    CHECK(helpers::compile_and_run(R"(
        const smash = fn(k: i32): i32 {
            let mut a: [64]i32 = @splat(k);
            a[3] = k;
            return a[5];
        };
        const Pt = struct { x: i32, ys: [2]i32, pub const last = fn(&self): &i32 { return &self.ys[1]; }; };
        const part = fn(n: usize): []i32 { const xs = [_]i32{ 7, 8, 9 }; return xs[..n]; };
        const whole = fn(): []i32 { const xs = [_]i32{ 7, 8, 9 }; return xs[..]; };
        const one = fn(n: usize): &i32 { const xs = [_]i32{ 7, 8, 9 }; return &xs[n]; };
        const held = fn(): &i32 { const p: Pt = .{ .x = 1, .ys = .{ 4, 20 } }; return p.last(); };
        const captured = fn(n: usize): []i32 {
            const xs = [_]i32{ 7, 8, 9 };
            let g = fn(m: usize): []i32 { return xs[..m]; };
            return g(n);
        };
        pub const main = fn(): i32 {
            let a = part(2);
            let b = whole();
            let c = one(1);
            let d = held();
            let e = captured(3);
            _ = smash(1);
            return a[1] + b[2] + *c + *d + e[2];
        };
    )") == 54);
}

} // namespace ghoti::tests
