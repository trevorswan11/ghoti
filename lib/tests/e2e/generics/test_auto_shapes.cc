#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// Whether calling a function whose parameter `x` is a `pattern` with `given` is refused
[[nodiscard]] auto refuses(std::string_view pattern, std::string_view given) -> bool {
    return helpers::raised(fmt::format(R"(
        const Box = fn(comptime T: type): type {{ return struct {{ v: T }}; }};
        const f = fn(x: {}): usize {{ return @sizeOf(@TypeOf(x)); }};
        pub const main = fn(): i32 {{
            let n: u8 = 1;
            let bools: [2]bool = .{{ true, false }};
            return @intCast(f({}) + n + @intFromBool(bools[0]));
        }};
    )",
                                       pattern,
                                       given),
                           sema::error::TYPE_MISMATCH);
}

} // namespace

TEST_CASE("`auto` stands for the elements of nested slices and arrays (#1729)") {
    CHECK(helpers::compile_and_run(R"(
        const total = fn(rows: [][]auto): usize {
            let mut n: usize = 0;
            for (rows) |row| { n += row.len; }
            return n;
        };
        const corner = fn(grid: [2][2]auto): @TypeOf(grid[0][0]) { return grid[1][1]; };
        const length = fn(xs: [auto]u8): usize { return xs.len; };
        const cells = fn(xs: [auto][auto]auto): usize { return xs.len * 10 + xs[0].len; };
        pub const main = fn(): i32 {
            let a: [2]i32 = .{ 1, 2 };
            let b: [3]i32 = .{ 1, 2, 3 };
            let rows: [2][]i32 = .{ a[0..], b[0..] };
            let grid: [2][2]u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            let bytes: [7]u8 = @splat(0);
            let wide: [2][3]u16 = .{ @splat(0), @splat(0) };
            return @intCast(total(rows[0..]) + corner(grid) + length(bytes) + cells(wide));
        };
    )") == 5 + 4 + 7 + 23);
}

TEST_CASE("`auto` stands for a vector's lanes, a tuple's elements and a function's types") {
    CHECK(helpers::compile_and_run(R"(
        const first = fn(v: @Vector(4, auto)): @TypeOf(v[0]) { return v[0]; };
        const lanes = fn(v: @Vector(auto, u8)): usize { return @sizeOf(@TypeOf(v)); };
        const second = fn(t: struct { auto, u8 }): u8 { return t[1]; };
        const holds = fn(f: fn(x: auto): bool, x: i32): i32 { return @intFromBool(f(x)); };
        const makes = fn(f: fn(x: u8): auto): i32 { return @intCast(f(4)); };
        const positive = fn(x: i32): bool { return x > 0; };
        const widen = fn(x: u8): u64 { return @as(u64, x) * 2; };
        pub const main = fn(): i32 {
            let v: @Vector(4, i32) = .{ 3, 0, 0, 0 };
            let w: @Vector(8, u8) = @splat(0);
            let t: struct { bool, u8 } = .{ true, 5 };
            return first(v) + @as(i32, @intCast(lanes(w))) + second(t) + holds(positive, 1) + makes(widen);
        };
    )") == 3 + 8 + 5 + 1 + 8);
}

TEST_CASE("`auto` stands for part of a constructor's argument, and of each value of a pack") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const read = fn(b: Box(^auto)): i32 { return @intCast(*b.v); };
        const rows = fn(b: Box([][]auto)): usize { return b.v.len; };
        const lengths = fn(xs: []auto...): usize {
            let mut n: usize = 0;
            unroll for (xs) |x| { n = n * 10 + x.len; }
            return n;
        };
        pub const main = fn(): i32 {
            let x: u8 = 9;
            let b: Box(^u8) = .{ .v = ^x };
            let row: [2]u8 = .{ 1, 2 };
            let table: [1][]u8 = .{row[0..]};
            let c: Box([][]u8) = .{ .v = table[0..] };
            let ints: [3]i32 = .{ 1, 2, 3 };
            return read(b) + @as(i32, @intCast(rows(c) + lengths(row[0..], ints[0..])));
        };
    )") == 9 + 1 + 23);
}

TEST_CASE("A pattern refuses an argument of another shape") {
    CHECK(refuses("[][]auto", "bools[0..]"));
    CHECK(refuses("[auto]u8", "bools"));
    CHECK(refuses("[auto]u8", "n"));
    CHECK(refuses("@Vector(4, auto)", "n"));
    CHECK(refuses("struct { auto, u8 }", "n"));
    CHECK(refuses("fn(x: auto): bool", "n"));
    CHECK(refuses("Box(^auto)", "Box(u8){ .v = n }"));
}

TEST_CASE("`[]auto` takes a plain slice, and `[:0]auto` one with a sentinel") {
    CHECK(helpers::compile_and_run(R"(
        const eql = fn(a: []auto, b: @TypeOf(a)): bool { return a.len == b.len; };
        const plain = fn(a: []auto): bool { return @TypeOf(a) == []u8; };
        const kept = fn(a: [:0]auto): bool { return @TypeOf(a) == [:0]u8; };
        const three = fn(a: [3]auto): bool { return @TypeOf(a) == [3]u8; };
        pub const main = fn(): i32 {
            let mut buf: [2]u8 = .{ 104, 105 };
            let z: [:0]u8 = "hi";
            let s: []u8 = buf[0..];
            let mut n: i32 = 0;
            n += @intFromBool(eql("hi", s));
            n += @intFromBool(eql(s, "hi"));
            n += @intFromBool(eql(z, s));
            n += @intFromBool(plain("hi") and plain(z) and plain(s));
            n += @intFromBool(kept("hi") and kept(z));
            n += @intFromBool(three("abc"));
            return n;
        };
    )") == 6);
    CHECK(refuses("[:0]auto", "bools[0..]"));
}

TEST_CASE("A `comptime` parameter's pattern takes its shape from the value it is given") {
    CHECK(helpers::compile_and_run(R"(
        const size = fn(comptime xs: [auto]u8): usize { return xs.len; };
        const each = fn(comptime xs: [auto]u8...): usize {
            let mut n: usize = 0;
            unroll for (xs) |x| { n = n * 10 + x.len; }
            return n;
        };
        pub const main = fn(): i32 {
            const two: [2]u8 = .{ 1, 2 };
            const three: [3]u8 = .{ 1, 2, 3 };
            return @intCast(size(two) * 100 + each(two, three));
        };
    )") == 223);
}

TEST_CASE("Only what `auto` stands for may differ, and a pattern has no size") {
    CHECK(refuses("Box([auto]u8)", "Box([2]bool){ .v = bools }"));
    CHECK(refuses("Box(struct { auto, u8 })", "Box(struct { u8, bool }){ .v = .{ n, true } }"));
    CHECK(helpers::raised(R"(
        const f = fn(v: @Vector([]auto, u8)): usize { return @sizeOf(@TypeOf(v)); };
        pub const main = fn(): i32 { let v: @Vector(4, u8) = @splat(1); return @intCast(f(v)); };
    )",
                          sema::error::TYPE_USED_AS_VALUE));
    CHECK(helpers::raised(R"(
        const f = fn(dummy: auto, x: [@sizeOf(@Vector(4, auto))]u8): usize { _ = dummy; return x.len; };
        pub const main = fn(): i32 { let x: [0]u8 = .{}; return @intCast(f(1i32, x)); };
    )",
                          sema::error::ILLEGAL_AUTO_USAGE));
}

TEST_CASE("`Box([auto]u8)` takes a box of `u8`s of any length") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const last = fn(b: Box([auto]u8)): i32 { return b.v[b.v.len - 1]; };
        pub const main = fn(): i32 {
            let two: Box([2]u8) = .{ .v = .{ 3, 9 } };
            let three: Box([3]u8) = .{ .v = .{ 1, 2, 4 } };
            return last(two) * 10 + last(three);
        };
    )") == 94);
}

TEST_CASE("Only a plain `auto` stands for how many there are") {
    const std::string_view shape{GENERATE("@Vector(Box(auto), auto)", "[Box(auto)]u8")};
    CAPTURE(shape);
    CHECK(helpers::raised(
        fmt::format("const Box = fn(comptime T: type): type {{ return struct {{ v: T }}; }};"
                    "const f = fn(v: {}): i32 {{ _ = v; return 1; }};"
                    "pub const main = fn(): i32 {{ let v: @Vector(4, u8) = @splat(1); return "
                    "f(v); }};",
                    shape),
        sema::error::TYPE_USED_AS_VALUE));
}

} // namespace ghoti::tests
