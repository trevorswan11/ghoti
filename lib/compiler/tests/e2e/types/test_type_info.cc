#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`builtin.Signedness` values construct and match") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let s: builtin.Signedness = .signed;
            return match (s) {
                .signed => 1,
                .unsigned => 0,
            };
        };
    )") == 1);
}

TEST_CASE("`builtin.CallConv` matches `ast::calling_convention`'s spellings") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let cc: builtin.CallConv = .c;
            return match (cc) {
                .c => 1,
                .sysv, .win64, .stdcall, .fastcall, .aapcs, .winapi => 0,
            };
        };
    )") == 1);
}

TEST_CASE("`builtin.IntInfo` carries a bit width and signedness") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let info: builtin.IntInfo = .{ .bits = 32, .signedness = .signed };
            return @intCast(i32, info.bits);
        };
    )") == 32);
}

TEST_CASE("`builtin.FloatInfo` carries a bit width") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let info: builtin.FloatInfo = .{ .bits = 64 };
            return @intCast(i32, info.bits);
        };
    )") == 64);
}

TEST_CASE("the full `builtin.TypeInfo` union (all 18 arms) resolves cleanly") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T: type = builtin.TypeInfo;
            _ = T;
            return 0;
        };
    )") == 0);
}

TEST_CASE("a same-named sibling member doesn't shadow an outer type once it's itself resolved") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) {
            @"void": bool,
            @"first": void,
        };
        pub const main = fn(): i32 {
            let mut u = U{ .@"void" = true };
            return if (u.@"void") 1 else 0;
        };
    )") == 1);
}

TEST_CASE("a same-named sibling member doesn't shadow an outer type regardless of declaration "
          "order") {
    CHECK(helpers::compile_and_run(R"(
        const Before = union(enum) {
            other: void,
            @"void": i32,
        };
        pub const main = fn(): i32 {
            if (@bitSizeOf(@TypeOf(Before{ .other = {} }.other)) != @bitSizeOf(void)) { return 1; }
            return 0;
        };
    )") == 0);
    CHECK(helpers::compile_and_run(R"(
        const After = union(enum) {
            @"void": i32,
            other: void,
        };
        pub const main = fn(): i32 {
            if (@bitSizeOf(@TypeOf(After{ .other = {} }.other)) != @bitSizeOf(void)) { return 1; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`@typeInfo` on integer and float types") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(i32)) {
                .int => |i| @intFromBool(i.signedness == .signed) + @intCast(i32, i.bits),
                _ => 0,
            };
        };
    )") == 33);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(u8)) {
                .int => |i| @intFromBool(i.signedness == .unsigned) * @intCast(i32, i.bits),
                _ => 0,
            };
        };
    )") == 8);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(f64)) {
                .float => |f| @intCast(i32, f.bits),
                _ => 0,
            };
        };
    )") == 64);
}

TEST_CASE("`@typeInfo` on `comptime_int` and `comptime_float`") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(comptime_int)) {
                .@"comptime_int" => 1,
                _ => 0,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(@TypeOf(42))) {
                .@"comptime_int" => 1,
                _ => 0,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(comptime_float)) {
                .@"comptime_float" => 1,
                _ => 0,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(@TypeOf(3.14))) {
                .@"comptime_float" => 1,
                _ => 0,
            };
        };
    )") == 1);
}

TEST_CASE("`@typeInfo` on `isize`/`usize` tags as `.int`, not `.internal`") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(usize)) {
                .int => |i| @intFromBool(i.signedness == .unsigned) * @intCast(i32, i.bits),
                _ => -1,
            };
        };
    )") == 64);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(isize)) {
                .int => |i| @intFromBool(i.signedness == .signed) * 10 + @intCast(i32, i.bits),
                _ => -1,
            };
        };
    )") == 74);
}

TEST_CASE("`@typeInfo` on payload-less kinds tags correctly") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(bool)) {
                .@"bool" => 1,
                _ => 0,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(void)) {
                .@"void" => 1,
                _ => 0,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(type)) {
                .@"type" => 1,
                _ => 0,
            };
        };
    )") == 1);
}

TEST_CASE("`@typeInfo` tags pointer, reference, slice, and array correctly") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(^i32)) { .pointer => 1, _ => 0 };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(&i32)) { .reference => 1, _ => 0 };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo([]i32)) { .slice => 1, _ => 0 };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo([5]i32)) {
                .array => |a| @intCast(i32, a.len),
                _ => 0,
            };
        };
    )") == 5);
}

TEST_CASE("`@typeInfo`'s pointer/array `is_mut` reads through a builtin-call argument") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(^mut i32)) {
                .pointer => |p| @intFromBool(p.is_mut),
                _ => -1,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (@typeInfo([5]i32)) {
                .array => |a| @intFromBool(a.is_mut),
                _ => -1,
            };
        };
    )") == 0);
}

TEST_CASE("`@typeInfo` on an enum tags correctly and reads `exhaustive`") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum { red, green, blue };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum" => |e| @intFromBool(e.exhaustive),
                _ => -1,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        const Color = enum { red, green, blue, _ };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum" => |e| @intFromBool(e.exhaustive),
                _ => -1,
            };
        };
    )") == 0);
}

TEST_CASE("`@typeInfo` on a struct tags correctly and reads its own flags") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(Point)) {
                .@"struct" => |s| @intFromBool(s.is_packed),
                _ => -1,
            };
        };
    )") == 0);
    CHECK(helpers::compile_and_run(R"(
        const P = extern struct { a: i32 };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(P)) {
                .@"struct" => |s| @intFromBool(s.is_extern),
                _ => -1,
            };
        };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        const P = packed struct { a: u4, b: u4 };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(P)) {
                .@"struct" => |s| @intCast(i32, s.backing_bits.unwrap()) + @intFromBool(s.is_packed) * 100,
                _ => -1,
            };
        };
    )") == 108);
    // Only a packed struct has a backing integer
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32 };
        pub const main = fn(): i32 {
            return @intFromBool(@typeInfo(S).@"struct".backing_bits == .none);
        };
    )") == 1);
    // `@Struct` takes a descriptor that leaves `backing_bits` out
    CHECK(helpers::compile_and_run(R"(
        const B = @Struct(.{
            .fields = &.{ .{ .name = "x", .type = i32 } },
            .is_extern = false,
            .is_packed = false,
        });
        pub const main = fn(): i32 { let b: B = .{ .x = 5 }; return b.x; };
    )") == 5);
}

TEST_CASE("`@typeInfo` on a union tags correctly and reads `tagged`") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) { a: i32, b: i32 };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(U)) {
                .@"union" => |u| @intFromBool(u.tagged),
                _ => -1,
            };
        };
    )") == 1);
}

TEST_CASE("`unroll for` over a match-captured payload's own slice field now works") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum { red, green, blue };
        const use = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum" => |e| blk: {
                    let mut count = 0;
                    unroll for (e.fields) |f| { count = count + 1; _ = f; }
                    break :blk count;
                },
                _ => -1,
            };
        };
        pub const main = fn(): i32 {
            return use();
        };
    )") == 3);
}

TEST_CASE("a match-captured payload's field is readable inside a nested `unroll for` body") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum { red, green, blue };
        const use = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum" => |e| blk: {
                    let mut total = 0;
                    unroll for (e.fields) |f| {
                        total = total + @intCast(i32, f.name.len);
                    }
                    break :blk total;
                },
                _ => -1,
            };
        };
        pub const main = fn(): i32 {
            return use();
        };
    )") == 12); // "red" + "green" + "blue" = 3 + 5 + 4
}

TEST_CASE("a plain runtime `if` on a match-captured payload field reads it correctly") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum { red, green, blue };
        const use = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum" => |e| if (e.exhaustive) 1 else 0,
                _ => -1,
            };
        };
        pub const main = fn(): i32 {
            return use();
        };
    )") == 1);
}

TEST_CASE("`if comptime` can fold a compile-time string's `.len`") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            if comptime ("hello".len == 5) {
                return 0;
            }
            return 1;
        };
    )") == 0);
}

TEST_CASE("`if comptime` can fold a compile-time slice range `arr[lo..hi]`") {
    CHECK(helpers::compile_and_run(R"(
        const eql = fn(comptime T: type, a: []T, b: []T): bool {
            if (a.len != b.len) return false;
            for (a, b) |x, y| { if (x != y) return false; }
            return true;
        };
        pub const main = fn(): i32 {
            if comptime (eql(u8, "hello world"[0..5], "hello")) {
                return 0;
            }
            return 1;
        };
    )") == 0);
}

TEST_CASE("`if comptime` can compare `@typeInfo(T)` against a bare tagged-union variant "
          "literal") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            if comptime (@typeInfo(u8) != .float) {
                return 0;
            }
            return 1;
        };
    )") == 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            if comptime (@typeInfo(f32) == .float) {
                return 0;
            }
            return 1;
        };
    )") == 0);
}

TEST_CASE("consecutive `unroll for` iterations that fold `if comptime` to the SAME branch "
          "don't corrupt an adjacent iteration's own (different) verdict") {
    CHECK(helpers::compile_and_run(R"(
        const Data = struct { count_x: f32, count_y: u32, other: bool };
        pub const main = fn(): i32 {
            let mut acc: i32 = 0;
            unroll for (@typeInfo(Data).@"struct".fields) |field| {
                if comptime (field.name.len == 7) {
                    acc += 1;
                }
            }
            return acc;
        };
    )") == 2);
}

TEST_CASE("a bare (non-`match`) `@typeInfo(T).int` field access spilled to memory materializes the "
          "real tagged-union payload") {
    constexpr std::string_view MATH_MOD{R"(
        pub const maxIntBits = fn(comptime T: type): i32 {
            const info = @typeInfo(T).int;
            return @intCast(i32, info.bits);
        };
    )"};
    CHECK(helpers::compile_and_run_tests(
              R"(
            import "sub/math.gh" as math;

            pub const eql = fn(comptime T: type, a: []T, b: []T): bool {
                if (a.len != b.len) return false;
                return true;
            };

            test "dummy" { @expect(eql(u8, "ab", "ab")); }
            test "maxIntBits(u1) reads the real payload" {
                @expect(math.maxIntBits(u1) == 1);
            }
        )",
              {helpers::mock_file{"sub/math.gh", MATH_MOD, "math"}}) == 0);
}

TEST_CASE("`if comptime` calling a `std.mem`-shaped `startsWith`/`eql` pair folds per-field "
          "inside an `unroll for` over `@typeInfo(T).fields`") {
    CHECK(helpers::compile_and_run(R"(
        const eql = fn(comptime T: type, a: []T, b: []T): bool {
            if (a.len != b.len) return false;
            if (a.len == 0) return true;
            if (@typeInfo(T) != .float and a.ptr == b.ptr) return true;
            for (a, b) |a_elem, b_elem| {
                if (a_elem != b_elem) return false;
            }
            return true;
        };
        const startsWith = fn(comptime T: type, haystack: []T, needle: []T): bool {
            return if (needle.len > haystack.len) false else eql(T, haystack[0..needle.len], needle);
        };
        const Data = struct { count_x: f32, count_y: u32, other: bool };
        pub const main = fn(): i32 {
            let mut acc: i32 = 0;
            unroll for (@typeInfo(Data).@"struct".fields) |field| {
                if comptime (startsWith(u8, field.name, "count_")) {
                    acc += 1;
                }
            }
            return acc;
        };
    )") == 2);
}

TEST_CASE("A `const` bound to `@typeInfo` is compared and matched at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const both_int = fn(comptime T: type, comptime V: type): bool {
            const t = @typeInfo(T);
            const v = @typeInfo(V);
            return t == .int and v == .int;
        };
        const not_float = fn(comptime T: type): bool {
            const t = @typeInfo(T);
            return t != .float;
        };
        const kind = fn(comptime T: type): i32 {
            const t = @typeInfo(T);
            return match (t) {
                .int => 1,
                .float => 2,
                _ => 3,
            };
        };
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            if (both_int(usize, i32)) { out += 1; }
            if comptime (both_int(u8, i8)) { out += 2; }
            if (!both_int(u8, bool)) { out += 4; }
            if (not_float(u8)) { out += 8; }
            out += kind(f64) * 16;
            return out;
        };
    )") == 1 + 2 + 4 + 8 + 32);
}

} // namespace ghoti::tests
