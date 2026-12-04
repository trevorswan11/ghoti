#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("reflection reports a missing alignment, tag or default as an empty Option (#806)") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { a, b };
        const Auto = union(enum) { a: i32, b: void };
        const Named = union(E) { a: i32, b: void };
        const S = struct { @[align(16)] x: i32, y: i32 = 3 };
        @[align(32)] const aligned = fn(): void {};
        const plain = fn(): void {};
        pub const main = fn(): i32 {
            if comptime (@typeInfo(Auto).@"union".tag_type.is_some()) return 1;
            if comptime (@typeInfo(Named).@"union".tag_type.unwrap() != E) return 2;
            const fields = @typeInfo(S).@"struct".fields;
            if comptime (fields[0].alignment.unwrap() != 16 or fields[1].alignment.is_some()) return 3;
            if comptime (fields[0].default_value.is_some() or fields[1].default_value.is_none()) return 4;
            if comptime (@typeInfo(^align(8) u8).pointer.alignment.unwrap() != 8) return 5;
            if comptime (@typeInfo(^u8).pointer.alignment.is_some()) return 6;
            if comptime (@typeInfo([]u8).slice.alignment.is_some()) return 7;
            if comptime (@typeInfo(aligned).function.alignment.unwrap() != 32) return 8;
            if comptime (@typeInfo(plain).function.alignment.is_some()) return 9;
            return 42;
        };
    )") == 42);
}

TEST_CASE("the type builtins take Options back") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { a, b };
        const Named = union(E) { a: i32, b: void };
        const S = struct { @[align(16)] x: i32, y: i32 = 3 };
        const P = @Pointer(.{ .child = u8, .is_mut = false, .is_volatile = false, .alignment = .of(4) });
        const Rebuilt = @Struct(@typeInfo(S).@"struct");
        const Tagged = @Union(@typeInfo(Named).@"union");
        pub const main = fn(): i32 {
            if comptime (P != ^align(4) u8) return 1;
            if comptime (@alignOf(Rebuilt) != 16) return 2;
            if comptime (@typeInfo(Tagged).@"union".tag_type.unwrap() != E) return 3;
            const r: Rebuilt = .{ .x = 39 };
            return r.x + r.y;
        };
    )") == 42);
}

TEST_CASE("a field whose default is a null pointer keeps it") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { p: ^i32 = nullptr, q: ^i32 };
        const Rebuilt = @Struct(@typeInfo(S).@"struct");
        pub const main = fn(): i32 {
            const fields = @typeInfo(S).@"struct".fields;
            if comptime (fields[0].default_value.is_none() or fields[1].default_value.is_some()) {
                return 1;
            }
            let x: i32 = 42;
            const r: Rebuilt = .{ .q = ^x };
            if (r.p != nullptr) return 2;
            return *r.q;
        };
    )") == 42);
}

} // namespace ghoti::tests
