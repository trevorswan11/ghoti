#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("Nested array element stores honor the outer index") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut h: [2]mut [2]mut u8 = undefined;
            h[0][0] = 1;
            h[0][1] = 2;
            h[1][0] = 3;
            h[1][1] = 4;
            return @as(i32, h[0][0]) + @as(i32, h[0][1]) * 10 + @as(i32, h[1][0]) * 100 / 3;
        };
    )") == 121);
}

TEST_CASE("Nested array row stores do not alias") {
    CHECK(helpers::compile_and_run(R"(
        const row = fn(a: u8, b: u8): [2]u8 {
            return [2]u8{a, b};
        };
        pub const main = fn(): i32 {
            let mut h: [2]mut [2]u8 = undefined;
            h[0] = row(1, 2);
            h[1] = row(3, 4);
            return @as(i32, h[0][0]) + @as(i32, h[0][1]) * 10 + @as(i32, h[1][0]) * 30 +
                   @as(i32, h[1][1]) * 40 - 200;
        };
    )") == 71);
}

TEST_CASE("Nested implicit literal initializes a const nested array") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let h: [2][2]u8 = .{.{1, 2}, .{3, 4}};
            return @as(i32, h[1][1]) + 10 * @as(i32, h[0][1]);
        };
    )") == 24);
}

TEST_CASE("Nested literal with explicit inner elements initializes a var nested array") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut h: [2]mut [2]u8 = .{[2]u8{1, 2}, [2]u8{3, 4}};
            return @as(i32, h[1][1]) + 10 * @as(i32, h[0][1]);
        };
    )") == 24);
}

TEST_CASE("Fully typed nested array literal") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let h = [2][2]u8{[2]u8{1, 2}, [2]u8{3, 4}};
            return @as(i32, h[1][1]) + 10 * @as(i32, h[0][1]);
        };
    )") == 24);
}

TEST_CASE("Three dimensional array with loop-indexed stores") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut c: [2]mut [2]mut [2]mut u8 = undefined;
            let mut n: u8 = 0;
            for (@as(usize, 0)..2) |i| {
                for (@as(usize, 0)..2) |j| {
                    for (@as(usize, 0)..2) |k| {
                        c[i][j][k] = n;
                        n += 1;
                    }
                }
            }
            return @as(i32, c[1][0][1]) * 10 + @as(i32, c[0][1][1]);
        };
    )") == 53);
}

TEST_CASE("Nested array with comptime dimensions and runtime indices") {
    CHECK(helpers::compile_and_run(R"(
        const N: usize = 3;
        pub const main = fn(): i32 {
            let mut m: [N]mut [N]mut i32 = undefined;
            for (@as(usize, 0)..N) |i| {
                for (@as(usize, 0)..N) |j| {
                    m[i][j] = @intCast(i * N + j);
                }
            }
            let mut i: usize = 2;
            return m[i][1] * 10 + m[1][i];
        };
    )") == 75);
}

TEST_CASE("Nested array struct field and lengths") {
    CHECK(helpers::compile_and_run(R"(
        const G = struct { m: [2][3]i32, };
        pub const main = fn(): i32 {
            let g = G{ .m = .{.{1, 2, 3}, .{4, 5, 6}} };
            return g.m[1][2] * 10 + g.m[0][1] + @as(i32, @intCast(g.m.len)) +
                   @as(i32, @intCast(g.m[0].len)) * 2;
        };
    )") == 70);
}

TEST_CASE("Nested array module-scope globals") {
    CHECK(helpers::compile_and_run(R"(
        let mut grid: [2]mut [2]mut i32 = .{.{1, 2}, .{3, 4}};
        const cg: [2][2]i32 = .{.{5, 6}, .{7, 8}};
        pub const main = fn(): i32 {
            grid[1][0] = 9;
            return grid[1][0] * 10 + grid[0][1] + cg[1][1];
        };
    )") == 100);
}

TEST_CASE("Nested array passed and returned by value") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(m: [2][2]i32): i32 {
            return m[0][0] + m[0][1] * 2 + m[1][0] * 3 + m[1][1] * 4;
        };
        const mk = fn(): [2][2]i32 {
            return .{.{1, 2}, .{3, 4}};
        };
        pub const main = fn(): i32 {
            return sum(mk());
        };
    )") == 30);
}

TEST_CASE("For loop over nested array rows") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let m: [2][3]i32 = .{.{1, 2, 3}, .{4, 5, 6}};
            let mut t: i32 = 0;
            for (m) |row| {
                for (row) |x| {
                    t = t * 2 + x;
                }
            }
            return t - 20;
        };
    )") == 100);
}

TEST_CASE("Nested array row read is a copy") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut h: [2]mut [2]mut u8 = .{.{1, 2}, .{3, 4}};
            let row = h[1];
            h[1][0] = 9;
            return @as(i32, row[0]) + @as(i32, h[1][0]) * 10;
        };
    )") == 93);
}

TEST_CASE("Slice of nested array rows") {
    CHECK(helpers::compile_and_run(R"(
        const total = fn(rows: [][2]u8): i32 {
            let mut t: i32 = 0;
            for (rows) |r| {
                t = t * 10 + @as(i32, r[0]) + @as(i32, r[1]);
            }
            return t;
        };
        pub const main = fn(): i32 {
            let mut m: [3]mut [2]u8 = .{.{1, 2}, .{3, 4}, .{0, 1}};
            let s: [][2]u8 = m[0..];
            return total(s[1..]) + @as(i32, s[0][1]);
        };
    )") == 73);
}

TEST_CASE("Nested array mutated in a comptime function") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(): i32 {
            let mut m: [2]mut [2]mut i32 = .{.{1, 2}, .{3, 4}};
            m[1][0] = 7;
            return m[1][0] * 10 + m[0][1];
        };
        pub const main = fn(): i32 {
            const v = f();
            return v;
        };
    )") == 72);
}

TEST_CASE("Rows of `[N][M]mut T` are fixed while their elements are written") {
    CHECK(helpers::compile_and_run(R"(
        const fill = fn(row: []mut u8, v: u8): void { for (row) |&mut x| { *x = v; } };

        pub const main = fn(): i32 {
            let a: [3][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 }, .{ 5, 6 } };
            a[1][0] = 9;
            let p = ^mut a[2][1];
            *p = 7;
            fill(a[0][0..], 4);
            let s: []mut u8 = a[0][0..];
            s[1] = 8;
            for (a) |&row| { row[0] += 1; }
            for (a[2]) |&mut x| { *x += 10; }
            return @intCast(i32, a[1][0]) + @intCast(i32, a[2][0]) + @intCast(i32, a[2][1]) +
                   @intCast(i32, a[0][0]) + @intCast(i32, a[0][1]);
        };
    )") == 10 + 16 + 17 + 5 + 8);
}

TEST_CASE("A `[N]mut` field of a `let` struct is written in place by a loop") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { items: [2]mut u8 };
        pub const main = fn(): i32 {
            let s: S = .{ .items = .{ 1, 2 } };
            for (s.items) |&mut x| { *x += 5; }
            return @intCast(i32, s.items[0]) * 10 + @intCast(i32, s.items[1]);
        };
    )") == 67);
}

TEST_CASE("Nested and field `[N]mut` elements are written at compile time under a `let`") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { items: [2]mut u8, n: u8 };
        const make = fn(): S {
            let s: S = .{ .items = .{ 1, 2 }, .n = 3 };
            s.items[0] = 10;
            return s;
        };
        const grid = fn(): [2][2]mut u8 {
            let g: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            g[0][0] = 5;
            for (g[1]) |&mut x| { *x += 1; }
            return g;
        };
        const copied = fn(): u8 {
            let t: S = .{ .items = .{ 1, 1 }, .n = 1 };
            let u = t;
            t.items[0] = 4;
            return u.items[0] * 10 + t.items[0];
        };
        const S1 = make();
        const G = grid();
        const C = copied();
        pub const main = fn(): i32 {
            return @intCast(i32, S1.items[0] + G[0][0] + G[1][0] + G[1][1] + C);
        };
    )") == 10 + 5 + 4 + 5 + 14);
}

TEST_CASE("A `[N]mut` row or field of a constant global is read-only") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { items: [2]mut u8 };
        const G: S = .{ .items = .{ 1, 2 } };
        const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
        pub const main = fn(): i32 {
            let mut t: u8 = 0;
            for (G.items) |x| { t += x; }
            let s: []u8 = H[1][0..];
            return @intCast(i32, t + s[1] + G.items[1]);
        };
    )") == 3 + 4 + 2);
}

TEST_CASE("Pointers, references and slices write nested `mut` elements") {
    CHECK(helpers::compile_and_run(R"(
        const by_ref = fn(r: &[3][2]mut u8): void { r[0][0] = 10; };
        const by_slice = fn(s: [][2]mut u8): void { s[1][0] = 20; };
        const row = fn(s: []mut u8): void { s[1] = 30; };

        pub const main = fn(): i32 {
            let a: [3][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 }, .{ 5, 6 } };
            let p = ^a;
            p[2][0] = 40;
            let q: ^[2]mut u8 = ^a[2];
            q[1] = 50;
            by_ref(&a);
            by_slice(&a);
            let s: [][2]mut u8 = a[0..];
            row(s[1][0..]);
            for (s) |&r| { r[0] += 1; }
            return @intCast(i32, a[0][0]) + @intCast(i32, a[1][0]) + @intCast(i32, a[1][1]) +
                   @intCast(i32, a[2][0]) + @intCast(i32, a[2][1]);
        };
    )") == 11 + 21 + 30 + 41 + 50);
}

TEST_CASE("An implicit `&T` borrow lends a copy where borrowing in place would write") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            items: [2]mut u8,
            pub const poke = fn(&self): void { self.items[0] = 90; };
        };
        const H: [2]mut u8 = .{ 1, 2 };
        const G: S = .{ .items = .{ 3, 4 } };
        const flat = fn(r: &[2]mut u8): void { r[0] = 90; };
        const nested = fn(r: &[2][2]mut u8): void { r[0][0] = 90; };
        const holder = fn(s: &S): void { s.items[0] = 90; };

        pub const main = fn(): i32 {
            let a: [2]u8 = .{ 5, 6 };
            let b: [2][2]u8 = .{ .{ 7, 8 }, .{ 9, 10 } };
            flat(a);
            nested(b);
            flat(H);
            holder(G);
            G.poke();
            return @intCast(i32, a[0]) + @intCast(i32, b[0][0]) + @intCast(i32, H[0]) +
                   @intCast(i32, G.items[0]);
        };
    )") == 5 + 7 + 1 + 3);
}

TEST_CASE("A constant global is read through pointers, references and slices of it") {
    CHECK(helpers::compile_and_run(R"(
        const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
        const total = fn(s: [][2]u8): u8 { return s[0][0] + s[1][1]; };
        pub const main = fn(): i32 {
            let p = ^H;
            let r = &H[1];
            let s: [][2]u8 = H[0..];
            let mut t: u8 = 0;
            for (H) |&row| { t += row[1]; }
            return @intCast(i32, p[1][0] + r[0] + s[1][1] + total(&H) + t);
        };
    )") == 3 + 3 + 4 + 5 + 6);
}

} // namespace ghoti::tests
