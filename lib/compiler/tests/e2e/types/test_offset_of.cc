#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("@offsetOf agrees with where a field's address really is") {
    CHECK(helpers::compile_and_run(R"(
        const Ext = extern struct { a: u8, b: u32, c: u8, d: u64, e: [3]u8, f: u16 };
        const Packed = extern packed struct { a: u8, @[align(2)] b: u32, c: u64 };
        const Plain = struct { a: u8, b: u64, c: u16, d: []u8, e: bool };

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

} // namespace ghoti::tests
