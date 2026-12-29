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
        const P = @Pointer(u8, false, false, .some(4));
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
            let r: Rebuilt = .{ .q = ^x };
            if (r.p != nullptr) return 2;
            return *r.q;
        };
    )") == 42);
}

TEST_CASE("a reflected default is read where the program runs, behind its erased pointer") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { x: i32, y: i64 };
        const S = struct<'r> {
            a: i32,
            b: i32 = 7,
            c: []'r u8 = "hello",
            d: P = .{ .x = 3, .y = 40 },
            n: [3]u8 = .{ 1, 2, 3 },
        };
        const default_of = fn(comptime T: type, comptime i: usize): T {
            const f = @typeInfo(S).@"struct".fields[i];
            if comptime (f.default_value) |p| {
                let q: ^f.type = @ptrCast(p);
                return *q;
            }
            @panic("no default");
        };
        pub const main = fn(): i32 {
            const fields = @typeInfo(S).@"struct".fields;
            let b = @ptrCast(^i32, fields[1].default_value!);
            let c = @ptrCast(^[]u8, fields[2].default_value!);
            let d = @ptrCast(^P, fields[3].default_value!);
            let n = @ptrCast(^[3]u8, fields[4].default_value!);
            if (*b != 7 or c.len != 5 or (*c)[4] != 'o') return 1;
            if (d.x != 3 or d.y != 40 or (*n)[2] != 3) return 2;
            if (default_of(i32, 1) != 7 or default_of([]u8, 2)[0] != 'h') return 3;
            if (default_of(P, 3).y != 40 or default_of([3]u8, 4)[1] != 2) return 4;
            // The same pointer read while compiling gives the same value
            const f = fields[1];
            const folded = *@ptrCast(^i32, f.default_value!);
            if (folded != 7) return 5;
            return 42;
        };
    )") == 42);
}

TEST_CASE("an address erased to `^opaque` in a constant still reaches its value at run time") {
    CHECK(helpers::compile_and_run(R"(
        const X: i64 = 55;
        const ERASED: ^opaque = @ptrCast(^opaque, ^X);
        const Holder = struct { at: ^opaque, tag: u8 };
        const HELD: Holder = .{ .at = @ptrCast(^opaque, ^X), .tag = 3 };
        const erase = fn(comptime v: i32): ^opaque {
            const kept = v;
            return @ptrCast(^opaque, ^kept);
        };
        pub const main = fn(): i32 {
            let p = ERASED;
            let h = HELD;
            if (*@ptrCast(^i64, p) != 55) return 1;
            if (*@ptrCast(^i64, h.at) + h.tag != 58) return 2;
            let local = comptime erase(9);
            if (*@ptrCast(^i32, local) != 9) return 3;
            return 42;
        };
    )") == 42);
}

} // namespace ghoti::tests
