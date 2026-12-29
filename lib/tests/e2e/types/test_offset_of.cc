#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("@offsetOf agrees with where a field's address really is") {
    CHECK(helpers::compile_and_run(R"(
        const Ext = extern struct { a: u8, b: u32, c: u8, d: u64, e: [3]u8, f: u16 };
        const Packed = extern packed struct { a: u8, @[align(2)] b: u32, c: u64 };
        const Plain = struct<'r> { a: u8, b: u64, c: u16, d: []'r u8, e: bool };

        const at = fn(base: usize, field: usize): usize { return field - base; };

        pub const main = fn(): i32 {
            let ext: Ext = undefined;
            let base = @intFromPtr(^ext);
            if (at(base, @intFromPtr(^ext.b)) != @offsetOf(Ext, "b")) { return 1; }
            if (at(base, @intFromPtr(^ext.d)) != @offsetOf(Ext, "d")) { return 2; }
            if (at(base, @intFromPtr(^ext.e)) != @offsetOf(Ext, "e")) { return 3; }
            if (at(base, @intFromPtr(^ext.f)) != @offsetOf(Ext, "f")) { return 4; }

            let packed_: Packed = undefined;
            let packed_base = @intFromPtr(^packed_);
            if (at(packed_base, @intFromPtr(^packed_.b)) != @offsetOf(Packed, "b")) { return 5; }
            if (at(packed_base, @intFromPtr(^packed_.c)) != @offsetOf(Packed, "c")) { return 6; }

            let plain: Plain = undefined;
            let plain_base = @intFromPtr(^plain);
            if (at(plain_base, @intFromPtr(^plain.b)) != @offsetOf(Plain, "b")) { return 7; }
            if (at(plain_base, @intFromPtr(^plain.c)) != @offsetOf(Plain, "c")) { return 8; }
            if (at(plain_base, @intFromPtr(^plain.d)) != @offsetOf(Plain, "d")) { return 9; }
            if (at(plain_base, @intFromPtr(^plain.e)) != @offsetOf(Plain, "e")) { return 10; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Sorted fields, captures and constants land where @offsetOf says (#1383)") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: u8, b: u64, c: u16, d: u8 };
        @[layout(.declared)] const D = struct { a: u8, b: u64, c: u8 };
        const K: S = .{ .a = 1, .b = 2, .c = 3, .d = 4 };

        pub const main = fn(): i32 {
            let s: S = .{ .a = 5, .b = 6, .c = 7, .d = 8 };
            let base = @intFromPtr(^s);
            if (@intFromPtr(^s.b) - base != 0) { return 1; }
            if (@intFromPtr(^s.a) - base != @offsetOf(S, "a")) { return 2; }
            if (@intFromPtr(^s.d) - base != @offsetOf(S, "d")) { return 3; }
            if (s.a + s.d != 13 or s.b != 6 or s.c != 7) { return 4; }
            if (K.a != 1 or K.b != 2 or K.c != 3 or K.d != 4) { return 5; }

            let d: D = .{ .a = 1, .b = 2, .c = 3 };
            if (@intFromPtr(^d.c) - @intFromPtr(^d) != 16) { return 6; }

            let x: u8 = 9;
            let y: u64 = 10;
            let sum = fn(): u64 { return x + y; };
            if (sum() != 19) { return 7; }
            let t: struct { u8, u64, u8 } = .{ 1, 2, 3 };
            if (t.0 + t.2 != 4 or t.1 != 2) { return 8; }
            return 0;
        };
    )") == 0);
}

} // namespace ghoti::tests
