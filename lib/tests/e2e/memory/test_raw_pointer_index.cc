#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("`p[i]` on a raw pointer is the item `i` after it, whatever the items are (#1713)") {
    // Each failing step returns its own number, at run time and at compile time
    CHECK(helpers::compile_and_run(R"(
        const read_at = fn(comptime T: type, p: ^T, i: usize): T { return p[i]; };
        const write_at = fn(comptime T: type, p: ^mut T, i: usize, v: T): void { p[i] = v; };
        const work = fn(): i32 {
            let mut plain = [_]i32{ 1, 2, 3 };
            let mut rows = [_][2]i32{ .{ 1, 2 }, .{ 3, 4 }, .{ 5, 6 } };
            let mut cubes = [_][2][2]i32{ .{ .{ 1, 2 }, .{ 3, 4 } }, .{ .{ 5, 6 }, .{ 7, 8 } } };
            let mut a = [_]i32{ 1, 2 };
            let mut b = [_]i32{ 3, 4 };
            let mut views: [2][]mut i32 = undefined; views[0] = a[..]; views[1] = b[..];
            let p = ^mut plain[0]; let r = ^mut rows[0]; let c = ^mut cubes[0]; let v = ^mut views[0];
            if (p[1] != 2 or r[1][0] != 3 or c[1][0][1] != 6 or v[1][0] != 3) return 1;
            if ((*r)[1] != 2 or (*v)[1] != 2 or (*c)[1][0] != 3) return 2;
            p[2] = 9; r[2] = .{ 7, 8 }; r[1][1] = 40; (*r)[0] = 11; v[1][1] = 44; c[1][1] = .{ 70, 80 };
            if (plain[2] != 9 or rows[2][1] != 8 or rows[1][1] != 40 or rows[0][0] != 11 or b[1] != 44 or cubes[1][1][0] != 70) return 3;
            v[0] = v[1];
            if (views[0][0] != 3) return 4;
            if (read_at([2]i32, r, 2)[0] != 7 or read_at([]mut i32, v, 1)[1] != 44 or read_at(i32, p, 1) != 2) return 5;
            write_at([2]i32, r, 1, .{ 50, 60 }); write_at(i32, p, 0, 5);
            if (rows[1][0] != 50 or plain[0] != 5) return 6;
            let ref = &mut rows[0]; let sref = &mut views[1];
            ref[1] = 12;
            if (ref[1] != 12 or rows[0][1] != 12 or sref[0] != 3) return 7;
            let at = &r[2]; let raw = ^r[2];
            if (at[1] != 8 or (*raw)[0] != 7) return 8;
            let some = r[1..3];
            if (some.len != 2 or some[1][0] != 7) return 9;
            if (r[0].len != 2 or v[1].len != 2) return 10;
            return 0;
        };
        const KNOWN = work();
        pub const main = fn(): i32 { return if (work() == 0) KNOWN * 20 else work(); };
    )") == 0);
}

TEST_CASE("A reference to a slice indexes the slice at compile time too") {
    CHECK(helpers::compile_and_run(R"(
        const w = fn(): i32 { let mut a = [_]i32{ 7, 8 }; let mut v: [1][]mut i32 = undefined; v[0] = a[..]; let r = &mut v[0]; r[1] = 9; return r[1] * 10 + a[1]; };
        const K = w();
        pub const main = fn(): i32 { return if (K == 99 and w() == 99) 0 else 1; };
    )") == 0);
}

TEST_CASE("A pointer into a constant slices the items from there on, as it does at run time") {
    CHECK(helpers::compile_and_run(R"(
        const ROWS = [_][2]i32{ .{ 1, 2 }, .{ 3, 4 }, .{ 5, 6 } };
        const P = ^ROWS[0];
        const K = P[1..3][1][0];
        const V: [][2]i32 = ROWS[..];
        const R = &V;
        const L = R[0].len;
        pub const main = fn(): i32 { return if (R[1][0] == 3) K * 10 + @intCast(i32, L) else 1; };
    )") == 52);
}

TEST_CASE("An index through a raw pointer may step back, and keeps the pointer's alignment") {
    CHECK(helpers::compile_and_run(R"(
        const back = fn(): i32 {
            let mut rows = [_][2]i32{ .{ 1, 2 }, .{ 3, 4 } };
            let p = ^mut rows[1];
            let i: isize = -1;
            p[i][0] = 5;
            return p[i][0] + rows[0][1];
        };
        const K = back();
        const ROWS = [_][2]i32{ .{ 1, 2 }, .{ 3, 4 } };
        const V: [][2]i32 = ROWS[..];
        const L = V.ptr[0..2][1][1];
        pub const main = fn(): i32 {
            let mut bytes: [24]u8 = @splat(0);
            let p = @ptrCast(^align(1) mut [2]u32, ^mut bytes[1]);
            p[1] = .{ 7, 8 };
            if (p[1][1] != 8 or bytes[9] != 7) { return 1; }
            return if (K == back()) K * 10 + L else 2;
        };
    )") == 74);
}

} // namespace ghoti::tests
