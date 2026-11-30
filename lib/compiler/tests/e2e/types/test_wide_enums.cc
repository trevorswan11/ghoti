#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("An enum backed by an integer past 64 bits keeps every value") {
    CHECK(helpers::compile_and_run(R"(
        const Big = enum : u200 { low = 1, high = 1 << 150, top = (1 << 200) - 1 };
        const Neg = enum : i128 { min = -(1 << 127), zero = 0 };
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            let h: Big = .high;
            if (@backingInt(h) == 1 << 150) { out += 1; }
            if (@backingInt(Big.top) >> 199 == 1) { out += 2; }
            const raw: u200 = 1 << 150;
            if (@fromBackingInt(Big, raw) == .high) { out += 4; }
            if (@backingInt(Neg.min) < 0) { out += 8; }
            match (h) {
                .low => {},
                .high => { out += 16; },
                .top => {},
            }
            if (@tagName(Big.top).len == 3) { out += 32; }
            return out;
        };
    )") == 1 + 2 + 4 + 8 + 16 + 32);
}

TEST_CASE("Wide enum values fold at compile time and reflect through `@typeInfo`") {
    CHECK(helpers::compile_and_run(R"(
        const Big = enum : u130 { a = 1 << 129, b };
        const info = @typeInfo(Big).enum;
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            comptime {
                @assert(@backingInt(Big.b) == (1 << 129) + 1, "b follows a");
            }
            if (info.fields[0].value == 1 << 129) { out += 1; }
            if (info.fields[1].value == (1 << 129) + 1) { out += 2; }
            if (@sizeOf(Big) == 32) { out += 4; }
            return out;
        };
    )") == 1 + 2 + 4);
}

TEST_CASE("`@Enum` builds an enum with values past 64 bits and checks they fit its tag") {
    CHECK(helpers::compile_and_run(R"(
        const E = @Enum(.{
            .tag_type = u100,
            .fields = [2]builtin.EnumFieldInfo{
                .{ .name = "x", .value = 1 << 90 },
                .{ .name = "y", .value = 3 },
            },
            .exhaustive = true,
        });
        pub const main = fn(): i32 {
            const e: E = .x;
            return if (@backingInt(e) == 1 << 90 and @backingInt(E.y) == 3) 7 else 0;
        };
    )") == 7);
    CHECK(helpers::raised(R"(
        const E = @Enum(.{
            .tag_type = u8,
            .fields = [1]builtin.EnumFieldInfo{.{ .name = "x", .value = 256 }},
            .exhaustive = true,
        });
        const v: E = .x;
    )",
                          sema::error::LITERAL_OUT_OF_RANGE));
}

TEST_CASE("Merging wide enums picks a tag type that holds every value") {
    CHECK(helpers::compile_and_run(R"(
        const A = enum : u100 { a = 1 << 99 };
        const B = enum : u8 { b };
        const AB = A || B;
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            const v: AB = .b;
            if (@backingInt(v) == (1 << 99) + 1) { out += 1; }
            if (@backingInt(AB.a) == 1 << 99) { out += 2; }
            return out;
        };
    )") == 1 + 2);
}

TEST_CASE("A wide enum value that doesn't fit its tag type is reported") {
    CHECK(helpers::raised("const E = enum : u70 { a = 1 << 70 };\nconst v: E = .a;",
                          sema::error::LITERAL_OUT_OF_RANGE));
    CHECK(helpers::raised("const E = enum : u128 { a = 1 << 128 };\nconst v: E = .a;",
                          sema::error::LITERAL_OUT_OF_RANGE));
}

TEST_CASE("A runtime body reads a `comptime_int` field of a known value at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { v: comptime_int };
        const s = S{ .v = 1 << 100 };
        const Big = enum : u130 { a = 1 << 129, b };
        const info = @typeInfo(Big).enum;
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            if (s.v == 1 << 100) { out += 1; }
            if (info.fields[1].value == (1 << 129) + 1) { out += 2; }
            const f = info.fields[0];
            if (f.value == 1 << 129) { out += 4; }
            return out;
        };
    )") == 1 + 2 + 4);
}

} // namespace ghoti::tests
