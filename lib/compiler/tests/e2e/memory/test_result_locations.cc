#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("results written in place give the values they would by copy") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [64]u64, b: u64 };
        const Pair = struct { l: Big, r: Big };

        const build = fn(x: u64): Big {
            let mut r: Big = .{ .a = undefined, .b = 0 };
            r.b = x;
            r.a[63] = x * 2;
            return r;
        };
        const lit = fn(x: u64): Big { return .{ .a = @splat(x), .b = x + 1 }; };
        const chain = fn(x: u64): Big { return build(x); };
        const pair = fn(x: u64): Pair { return .{ .l = build(x), .r = lit(x) }; };
        const sink = fn(p: ^Big): u64 { return p.b; };

        pub const main = fn(): i32 {
            let v = chain(3);              // 3, 6
            let w = lit(4);                // 5, 4
            let p = pair(6);               // 6, 12, 7, 6
            let total = v.b + v.a[63] + sink(^w) + w.a[10] + p.l.b + p.l.a[63] + p.r.b + p.r.a[0];
            return @intCast(i32, total);
        };
    )") == 3 + 6 + 5 + 4 + 6 + 12 + 7 + 6);
}

TEST_CASE("a binding copied from another stays a copy") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [16]u64, b: u64 };
        const lit = fn(x: u64): Big { return .{ .a = @splat(x), .b = x }; };

        pub const main = fn(): i32 {
            let a = lit(1);
            let mut b = a;
            b.b = 10;
            b.a[0] = 20;
            return @intCast(i32, a.b + a.a[0] + b.b + b.a[0]); // 1 + 1 + 10 + 20
        };
    )") == 32);
}

TEST_CASE("a binding made in a loop is made afresh each time") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [16]u64, b: u64 };
        const lit = fn(x: u64): Big { return .{ .a = @splat(x), .b = x }; };

        pub const main = fn(): i32 {
            let mut acc: Big = lit(0);
            let mut sum: u64 = 0;
            for (0..4) |i| {
                let fresh = lit(@intCast(u64, i));
                // A literal reading the last value before the new one replaces it
                let next: Big = .{ .a = acc.a, .b = acc.b + fresh.b };
                acc = next;
                sum += fresh.a[3];
            }
            return @intCast(i32, acc.b * 10 + sum); // b = 0+1+2+3, sum = 6
        };
    )") == 66);
}

TEST_CASE("a returned literal reading the caller's earlier value is built correctly") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: [8]i64, x: i64, y: i64 };
        const swap = fn(p: P): P { return .{ .a = p.a, .x = p.y, .y = p.x }; };

        pub const main = fn(): i32 {
            let mut p: P = .{ .a = @splat(1), .x = 2, .y = 3 };
            p = swap(p);
            let q = swap(p);
            return @intCast(i32, p.x * 10 + p.y + q.x * 100 + p.a[7]); // 30 + 2 + 200 + 1
        };
    )") == 233);
}

TEST_CASE("a generator and a future returned from a constructor run in place") {
    CHECK(helpers::compile_and_run(R"(
        const evens = gen fn(below: u32): u32 {
            for (0..below) |i| {
                if (i % 2 == 0) yield i;
            }
        };
        const make = fn(n: u32): @TypeOf(evens(0)) { return evens(n); };

        pub const main = fn(): i32 {
            let mut g = make(10);
            let mut sum: u32 = 0;
            while (g.next()) |v| { sum += v; }
            return @intCast(i32, sum);
        };
    )") == 20);
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("a returned local is built where the caller wants it, with the value it had") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [32]u64, b: u64 };
        const init = fn(p: &mut Big, x: u64): void { p.b = x; p.a[0] = x + 1; };

        // Every return gives `r`, whose address escapes into `init`
        const nrvo = fn(x: u64): Big {
            let mut r: Big = undefined;
            init(&mut r, x);
            if (x > 100) return r;
            r.b += 1;
            return r;
        };
        // A defer writing `r` after the value is taken must not change it
        const deferred = fn(x: u64): Big {
            let mut r: Big = .{ .a = @splat(0), .b = x };
            defer r.b = 0;
            return r;
        };
        // Two locals, either returned
        const either = fn(c: bool): Big {
            let a: Big = .{ .a = @splat(1), .b = 10 };
            let b: Big = .{ .a = @splat(2), .b = 20 };
            if (c) return a;
            return b;
        };
        // A literal reading the local the other return gives
        const swapped = fn(c: bool): Big {
            let mut r: Big = .{ .a = @splat(5), .b = 6 };
            r.a[1] = 7;
            if (c) return .{ .a = r.a, .b = r.a[1] };
            return r;
        };

        pub const main = fn(): i32 {
            let n = nrvo(3);       // b 4, a[0] 4
            let d = deferred(9);   // b 9
            let e = either(true);  // b 10
            let f = either(false); // b 20
            let s = swapped(true); // b 7, a[0] 5
            let t = swapped(false); // b 6, a[1] 7
            return @intCast(i32, n.b + n.a[0] + d.b + e.b + f.b + s.b + s.a[0] + t.b + t.a[1]);
        };
    )") == 4 + 4 + 9 + 10 + 20 + 7 + 5 + 6 + 7);
}

TEST_CASE("a local moved into a literal stays apart while a pointer into it is still used") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { g: [8]u8, x: u8 };

        // `p` still points at `g` after `g` is copied, so `g` can't live in the literal
        const held = fn(): S {
            let mut g: [8]u8 = @splat(1);
            let p = ^mut g[0];
            let s: S = .{ .g = g, .x = 0 };
            *p = 9;
            return s;
        };
        // Captures that end before the copy let `g` live in the result
        const captured = fn(): S {
            let mut g: [8]u8 = @splat(1);
            for (g, 0..) |&mut cell, i| {
                if (i < 2) cell = 3;
            }
            return .{ .g = g, .x = g[7] };
        };

        pub const main = fn(): i32 {
            let h = held();
            let c = captured();
            return @intCast(i32, h.g[0]) * 10 + @intCast(i32, c.g[0] + c.g[1] + c.g[2] + c.x);
        };
    )") == 10 + 3 + 3 + 1 + 1);
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("an assignment is written in place only where nothing can see the difference") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [16]i64, x: i64, y: i64 };
        const lit = fn(v: i64): Big { return .{ .a = @splat(v), .x = v, .y = v + 1 }; };
        // Reads the old value through the reference it's given
        const mk = fn(p: &Big): Big { return .{ .a = p.a, .x = p.y, .y = p.x + 100 }; };

        let mut watched: ^mut Big = undefined;
        // Reads the old value through a pointer that escaped before the call
        const peek = fn(v: i64): Big {
            let old = watched.x;
            return .{ .a = @splat(v), .x = old, .y = v };
        };

        pub const main = fn(): i32 {
            let mut w = lit(1);
            w = lit(5);                               // x 5
            let mut p = lit(2);
            p = mk(&p);                               // x 3, y 102
            let mut q = lit(3);
            q = .{ .a = q.a, .x = q.y, .y = q.x };    // x 4, y 3
            let mut r = lit(7);
            watched = ^mut r;
            r = peek(8);                              // x 7, y 8
            let mut sum: i64 = 0;
            for (0..3) |i| {
                w = lit(@intCast(i64, i) + w.x);      // 5, 6, 8: sum 19
                sum += w.x;
            }
            return @intCast(i32, p.x + (p.y - 100) + q.x * 10 + q.y + r.x + r.y + sum);
        };
    )") == 3 + 2 + 40 + 3 + 7 + 8 + 19);
}

} // namespace ghoti::tests
