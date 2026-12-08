#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("@backingInt and @fromBackingInt round-trip an enum through its underlying type") {
    CHECK(helpers::compile_and_run(R"(
        const Level = enum : u8 { low = 3, mid = 7, high = 11 };

        pub const main = fn(): i32 {
            let mut l: Level = .mid;
            let raw: u8 = @backingInt(l);
            if (raw != 7u8) { return 1; }
            let mut n: u8 = 11;
            let h: Level = @fromBackingInt(n);
            if (h != .high) { return 2; }
            let explicit = @fromBackingInt(Level, 3u8);
            if (explicit != .low) { return 3; }
            return @as(i32, @backingInt(h));
        };
    )") == 11);
}

TEST_CASE("@fromBackingInt accepts any value of a non-exhaustive enum") {
    CHECK(helpers::compile_and_run(R"(
        const Flags = enum { none, one, two, _ };

        pub const main = fn(): i32 {
            let mut n: i32 = 40;
            let f = @fromBackingInt(Flags, n);
            return @backingInt(f) + 2;
        };
    )") == 42);
}

TEST_CASE("@backingInt folds for a compile-time enum value") {
    CHECK(helpers::compile_and_run(R"(
        const Code = enum { ok = 5, fatal = 9 };
        const c: i32 = @backingInt(Code.fatal);
        const k: Code = @fromBackingInt(5);

        pub const main = fn(): i32 {
            if (k != .ok) { return 1; }
            return c;
        };
    )") == 9);
}

TEST_CASE("@backingInt and @fromBackingInt round-trip a packed struct") {
    CHECK(helpers::compile_and_run(R"(
        const Flags = packed struct { a: bool, b: u3, c: u4, };

        pub const main = fn(): i32 {
            let mut f: Flags = .{ .a = true, .b = 5, .c = 9 };
            let raw: u8 = @backingInt(f);
            if (@as(i32, raw) != 1 + (5 << 1) + (9 << 4)) { return 1; }
            let mut bits: u8 = 0b1010_0110;
            let g: Flags = @fromBackingInt(bits);
            if (g.a) { return 2; }
            if (@as(i32, g.b) != 3) { return 3; }
            if (@as(i32, g.c) != 10) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@backingInt and @fromBackingInt round-trip a packed union") {
    CHECK(helpers::compile_and_run(R"(
        const Word = packed union { whole: u16, low: u8, };

        pub const main = fn(): i32 {
            let mut n: u16 = 0x1234;
            let w: Word = @fromBackingInt(n);
            if (@as(i32, w.low) != 0x34) { return 1; }
            let back: u16 = @backingInt(w);
            if (back != 0x1234u16) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@fromBackingInt gives an inferred cast its target's backing integer (#894)") {
    CHECK(helpers::compile_and_run(R"(
        const Level = enum : u8 { low, mid, high };
        const Flags = packed struct { a: u4, b: u4 };

        pub const main = fn(): i32 {
            let mut wide: u32 = 0x1_02;
            let l = @fromBackingInt(Level, @truncate(wide));
            if (l != .high) { return 1; }
            wide = 0xf_a5;
            let f = @fromBackingInt(Flags, @truncate(wide));
            if (f.a != 5 or f.b != 10) { return 2; }
            let g: Flags = @fromBackingInt(@intCast(wide & 0xff));
            if (g.a != 5) { return 3; }
            const k = @fromBackingInt(Level, @intCast(1));
            if (k != .mid) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A packed aggregate's declared backing integer is what @backingInt gives (#901)") {
    CHECK(helpers::compile_and_run(R"(
        const S = packed struct(i8) { lo: u4, hi: u4 };
        const W = packed union(u16) { whole: u16, low: u8 };
        const known: S = .{ .lo = 1, .hi = 8 };

        pub const main = fn(): i32 {
            let mut s: S = .{ .lo = 0, .hi = 0xf };
            let raw: i8 = @backingInt(s);
            if (raw != -16) { return 1; }
            s.lo = 3;
            if (@backingInt(s) != -13) { return 2; }
            if (@backingInt(known) != -127) { return 3; }
            let back = @fromBackingInt(S, @as(i8, -1));
            if (back.lo != 15 or back.hi != 15) { return 4; }
            let w: W = @fromBackingInt(@as(u16, 0x1234));
            if (w.low != 0x34) { return 5; }
            let whole: u16 = @backingInt(w);
            if (whole != 0x1234) { return 6; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@backingInt of a known packed union is its bits, not its active field") {
    CHECK(helpers::compile_and_run(R"(
        const Word = packed union { whole: u16, low: u8 };
        const known: Word = .{ .low = 0x34 };

        pub const main = fn(): i32 {
            let w: Word = @fromBackingInt(@as(u16, 0x1234));
            let whole: u16 = @backingInt(w);
            if (whole != 0x1234) { return 1; }
            if (@backingInt(known) != 0x34) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@backingInt of a tagged union is its active tag") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = union(enum) { circle: f32, square: i32, none: void, };

        const tag_of = fn(s: Shape): i32 { return @backingInt(s); };

        pub const main = fn(): i32 {
            let mut s: Shape = .{ .square = 4 };
            if (tag_of(s) != 1) { return 1; }
            s = .{ .none = {} };
            if (@backingInt(s) != 2) { return 2; }
            return tag_of(.{ .circle = 1.5 });
        };
    )") == 0);
}

} // namespace ghoti::tests
