#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("An enum's underlying type may be a call expression that produces a type") {
    CHECK(helpers::compile_and_run(R"(
        const Identity = fn(comptime T: type): type { return T; };
        const Color = enum : Identity(i32) { red, green = 5, blue };
        pub const main = fn(): i32 {
            return @backingInt(Color.green);
        };
    )") == 5);
}

TEST_CASE("An enum's underlying type still accepts a plain identifier") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum : u8 { red, green = 5, blue };
        pub const main = fn(): i32 {
            return @intCast(i32, @backingInt(Color.green));
        };
    )") == 5);
}

TEST_CASE("An exhaustive enum with no backing written takes the smallest integer its values fit") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Small = enum { a, b, c };
        const Many = enum { first, last = 256 };
        const Signed = enum { lo = -1, hi = 300 };
        const Tiny = enum { neg = -128, pos = 127 };
        const Big = enum { x = 70000 };
        const Huge = enum { x = 0x1_0000_0000 };
        const Lone = enum { only };

        test "the backing integer" {
            @expect(@TypeOf(@backingInt(Small.a)) == u8 and @sizeOf(Small) == 1);
            @expect(@TypeOf(@backingInt(Many.first)) == u16 and @backingInt(Many.last) == 256);
            @expect(@TypeOf(@backingInt(Signed.lo)) == i16 and @backingInt(Signed.hi) == 300);
            @expect(@TypeOf(@backingInt(Tiny.neg)) == i8 and @backingInt(Tiny.neg) == -128);
            @expect(@TypeOf(@backingInt(Big.x)) == u32);
            @expect(@TypeOf(@backingInt(Huge.x)) == u64);
            @expect(@sizeOf(Lone) == 1);
        }

        test "what is built on it" {
            const U = union(Small) { a: u8, b: void, c: void };
            @expect(@sizeOf(builtin.Option(Small)) == 1);
            @expect(@sizeOf(U) == 2);
            @expect(@fromBackingInt(Small, @as(u8, 2)) == .c);
        }
    )") == 0);
}

TEST_CASE("A written backing, and an enum that holds unlisted values, keep their integer") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Wide = enum : u32 { a };
        const Open = enum { a, b, _ };

        test "sizes" {
            @expect(@sizeOf(Wide) == 4);
            @expect(@sizeOf(Open) == 4 and @TypeOf(@backingInt(Open.a)) == i32);
        }
    )") == 0);
}

} // namespace ghoti::tests
