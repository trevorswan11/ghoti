#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a positional `Alias{ ... }` literal initializes an array-type alias") {
    CHECK(helpers::compile_and_run(R"(
        const Row = [3]i32;
        pub const main = fn(): i32 {
            let r = Row{ 10, 20, 12 };
            return r[0] + r[1] + r[2];
        };
    )") == 42);
}

TEST_CASE("an implicit `.{ ... }` literal initializes an array from context") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r: [4]i32 = .{ 1, 2, 3, 4 };
            return r[0] + r[1] + r[2] + r[3];
        };
    )") == 10);
}

TEST_CASE("an array-alias literal is usable as a call argument") {
    CHECK(helpers::compile_and_run(R"(
        const Triple = [3]i32;
        const sum = fn(t: Triple): i32 { return t[0] + t[1] + t[2]; };
        pub const main = fn(): i32 {
            return sum(Triple{ 15, 15, 12 });
        };
    )") == 42);
}

TEST_CASE("an array-alias literal with the wrong element count is rejected") {
    helpers::expect_compile_error(R"(
        const Row = [3]i32;
        pub const main = fn(): i32 {
            let r = Row{ 1, 2 };
            return r[0];
        };
    )");
}

TEST_CASE("a bare `.{...}` nested as a positional array element parses and resolves") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const take = fn(arr: [2]P): i32 {
            return arr[0].a + arr[0].b + arr[1].a + arr[1].b;
        };
        pub const main = fn(): i32 {
            return take(.{
                .{ .a = 1, .b = 2 },
                .{ .a = 3, .b = 4 },
            });
        };
    )") == 10);
}

TEST_CASE("a single nested bare `.{...}` array element parses correctly") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        pub const main = fn(): i32 {
            let arr: [1]P = .{
                .{ .a = 5, .b = 6 },
            };
            return arr[0].a + arr[0].b;
        };
    )") == 11);
}

TEST_CASE("nested bare `.{...}` array elements mix with a trailing named entry sibling") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const Box = struct { items: [2]P, tag: i32 };
        pub const main = fn(): i32 {
            let box = Box{
                .items = .{
                    .{ .a = 1, .b = 1 },
                    .{ .a = 2, .b = 2 },
                },
                .tag = 9,
            };
            return box.items[0].a + box.items[1].b + box.tag;
        };
    )") == 12);
}

TEST_CASE("A compile-time `@memset` fills float elements with the repeated byte") {
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): f32 {
            let mut a: [2]mut f32 = undefined;
            @memset(a[0..], 0);
            return a[1] + 2.0;
        };
        const v = t();
        pub const main = fn(): i32 { return @intFromFloat(v); };
    )") == 2);
}

TEST_CASE("A vector type's initializer lists its lanes") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(2, i32);
        pub const main = fn(): i32 { const v = V{ 1, 2 }; return v[0] + v[1] * 10; };
    )") == 21);
}

TEST_CASE("`@intFromPtr` of a known address reads where runtime code stores it") {
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): i32 {
            const x: u8 = 3;
            const p = ^x;
            return if (@intFromPtr(p) != 0) 1 else 0;
        };
        pub const main = fn(): i32 { return t(); };
    )") == 1);
}

TEST_CASE("A compile-time `@memset` stores a struct value into every element") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32, b: [2]u8 };
        const t = fn(): i32 {
            let mut a: [2]mut S = undefined;
            @memset(a[0..], .{ .a = 1, .b = .{ 2, 3 } });
            return a[1].a + a[0].b[1];
        };
        const x = t();
        pub const main = fn(): i32 { return x; };
    )") == 4);
}

TEST_CASE("A compile-time pointer to one value is indexed at zero") {
    CHECK(helpers::compile_and_run(R"(
        const set = fn(p: ^mut i32): void { p[0] = 7; };
        const get = fn(p: ^i32): i32 { return p[0]; };
        const t = fn(): i32 { let mut x: i32 = 1; set(^mut x); let y: i32 = 4; return x + get(^y); };
        const v = t();
        pub const main = fn(): i32 { return v; };
    )") == 11);
}

TEST_CASE("an empty `.{}` initializes a zero-length array") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(xs: []u8): i32 { return @intCast(i32, xs.len); };
        pub const main = fn(): i32 {
            let mut none: [0]mut u8 = .{};
            let also: [0]u8 = .{};
            return count(none[0..]) + count(also[0..]) + 3;
        };
    )") == 3);
    CHECK(helpers::raised(R"(
        const f = fn(): void { let one: [1]u8 = .{}; _ = one; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A long array of one known element holds it in every element") {
    CHECK(helpers::compile_and_run(R"(
        const Cell = enum { empty, wall, open };
        const P = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let mut grid: [1000]mut Cell = @splat(.wall);
            grid[3] = .open;
            let ps: [64]P = @splat(.{ .x = 1, .y = 2 });
            let text: [40:0]u8 = @splat('a');
            let mut sum: i32 = 0;
            for (grid) |c| { sum += @intCast(i32, @backingInt(c)); }
            for (ps) |p| { sum += p.x + p.y; }
            for (text) |b| { if (b != 'a') { return -1; } }
            if (text[40] != 0) { return -2; }
            return sum - 1001 - 192;
        };
    )") == 0);
}

} // namespace ghoti::tests
