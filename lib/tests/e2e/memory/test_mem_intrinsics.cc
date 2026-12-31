#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("@memcpy copies a slice's worth of bytes") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut dst = [4uz]u8{ 0, 0, 0, 0 };
            let src = [4uz]u8{ 10, 20, 30, 40 };
            @memcpy(dst[0..4], src[0..4]);
            return @as(i32, dst[0]) + @as(i32, dst[1]) + @as(i32, dst[2]) + @as(i32, dst[3]);
        };
    )") == 100);
}

TEST_CASE("@memcpy scales the byte length by the element size") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut dst = [3uz]u32{ 0, 0, 0 };
            let src = [3uz]u32{ 1, 2, 3 };
            @memcpy(dst[0..3], src[0..3]);
            return @intCast(i32, dst[0]) + @intCast(i32, dst[1]) + @intCast(i32, dst[2]);
        };
    )") == 6);
}

TEST_CASE("@memset fills a mutable slice with a byte") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut buf = [5uz]u8{ 1, 2, 3, 4, 5 };
            @memset(buf[1..4], 0u8);
            return @as(i32, buf[0]) + @as(i32, buf[1]) + @as(i32, buf[2]) + @as(i32, buf[3]) +
                   @as(i32, buf[4]);
        };
    )") == 6);
}

TEST_CASE("@memset fills each element with the value, whatever its type (#1071)") {
    // A value whose bytes differ is stored per element, a repeated byte is filled as bytes
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: u32, b: u8 };
        const E = enum : u16 { x = 0x0101, y = 0x0102 };
        pub const main = fn(): i32 {
            let mut h = [_]u16{ 1, 1 };
            @memset(h[0..], 7);
            if (h[0] != 7 or h[1] != 7) { return 1; }
            let mut flags = [_]bool{ true, true };
            @memset(flags[0..], false);
            if (flags[0] or flags[1]) { return 2; }
            @memset(flags[0..], true);
            if (!flags[1]) { return 3; }
            let mut ps = [_]P{ .{ .a = 1, .b = 1 }, .{ .a = 2, .b = 2 } };
            @memset(ps[0..], .{ .a = 5, .b = 6 });
            if (ps[1].a != 5 or ps[0].b != 6) { return 4; }
            let mut w = [_]u32{ 3, 3, 3 };
            @memset(w[0..], 0xffffffff);
            if (w[2] != 0xffffffff) { return 5; }
            let v: u64 = 123456789;
            let mut big = [_]u64{ 0, 0, 0 };
            @memset(big[0..], v);
            if (big[2] != v) { return 6; }
            let mut fs = [_]f32{ 0, 0 };
            @memset(fs[0..], 1.5);
            if (fs[1] != 1.5) { return 7; }
            let mut es = [_]E{ .y, .y };
            @memset(es[0..], .x);
            if (es[1] != .x) { return 8; }
            let mut arr: [3]i16 = @splat(0);
            @memset(arr, -2);
            if (arr[2] != -2) { return 9; }
            let mut one = [_]u32{ 9 };
            @memset(one[0..0], 4);
            if (one[0] != 9) { return 10; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@memset rejects a value its elements can't hold") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): void { let mut a = [_]u16{ 1 }; @memset(a[0..], true); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("@memmove handles a forward-overlapping copy") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a = [5uz]u8{ 1, 2, 3, 4, 5 };
            @memmove(a[1..5], a[0..4]); // a becomes { 1, 1, 2, 3, 4 }
            return @as(i32, a[0]) + @as(i32, a[1]) + @as(i32, a[2]) +
                   @as(i32, a[3]) + @as(i32, a[4]);
        };
    )") == 11);
}

TEST_CASE("@memmove handles a backward-overlapping copy") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a = [5uz]u8{ 1, 2, 3, 4, 5 };
            @memmove(a[0..4], a[1..5]); // a becomes { 2, 3, 4, 5, 5 }
            return @as(i32, a[0]) + @as(i32, a[1]) + @as(i32, a[2]) +
                   @as(i32, a[3]) + @as(i32, a[4]);
        };
    )") == 19);
}

TEST_CASE("@memcpy rejects an immutable destination") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let dst = [2uz]u8{ 0, 0 };
            let src = [2uz]u8{ 1, 2 };
            @memcpy(dst[0..2], src[0..2]);
            return 0;
        };
    )");
}

TEST_CASE("@memcpy copies from an array behind a reference, at compile time too") {
    CHECK(helpers::compile_and_run(R"(
        const filled = fn(): i32 {
            let xs = [_]i32{ 1, 2 };
            let mut buf: [4]i32 = undefined;
            @memcpy(buf[..2], &xs);
            @memcpy(buf[2..], &[_]i32{ 3, 4 });
            return buf[0] * 1 + buf[1] * 2 + buf[2] * 3 + buf[3] * 4;
        };
        pub const main = fn(): i32 { comptime @assert(filled() == 30); return filled(); };
    )") == 30);
}

} // namespace ghoti::tests
