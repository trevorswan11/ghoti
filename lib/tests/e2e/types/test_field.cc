#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`@field` reads a struct's own field by a compile-time name") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let p = Point{ .x = 7, .y = 8 };
            return @field(p, "x") + @field(p, "y");
        };
    )") == 15);
}

TEST_CASE("`@field` reads a union's own field by a compile-time name") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) { a: i32, b: i32 };
        pub const main = fn(): i32 {
            let u = U{ .a = 42 };
            return @field(u, "a");
        };
    )") == 42);
}

TEST_CASE("`@field` reads through a pointer and a reference") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const via_ptr = fn(p: ^Point): i32 { return @field(p, "x"); };
        const via_ref = fn(p: &Point): i32 { return @field(p, "y"); };
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 3, .y = 4 };
            return via_ptr(^p) + via_ref(&p);
        };
    )") == 7);
}

TEST_CASE(
    "`@field`'s name argument may be any compile-time-foldable expression, not just a literal") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const field_name = fn(): []u8 { return "y"; };
        pub const main = fn(): i32 {
            let p = Point{ .x = 1, .y = 99 };
            return @field(p, field_name());
        };
    )") == 99);
}

TEST_CASE("`@field` is lvalue-capable: writing through it mutates the original") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 1, .y = 2 };
            @field(p, "x") = 10;
            return p.x;
        };
    )") == 10);
}

TEST_CASE("`@field` rejects an unknown field name") {
    helpers::expect_compile_error(R"(
        const Point = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let p = Point{ .x = 1, .y = 2 };
            return @field(p, "z");
        };
    )");
}

TEST_CASE("`@field` on a type reads a static `const` member by a compile-time name") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct {
            x: i32,
            const ORIGIN_X: i32 = 7;
        };
        pub const main = fn(): i32 {
            return @field(Point, "ORIGIN_X");
        };
    )") == 7);
}

TEST_CASE("`@field` on a type reads and writes a static `var` member by a compile-time name") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct {
            x: i32,
            let mut counter: i32 = 100;
        };
        pub const main = fn(): i32 {
            @field(Point, "counter") = 50;
            return @field(Point, "counter") + Point.counter;
        };
    )") == 100);
}

TEST_CASE("`@field` on a type rejects an instance-only data field") {
    helpers::expect_compile_error(R"(
        const Point = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            return @field(Point, "x");
        };
    )");
}

TEST_CASE("`@field` on a type gives its functions, as naming them does") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct {
            x: i32,
            const make = fn(): i32 { return 5; };
            const at = fn(&self, by: i32): i32 { return self.x * by; };
        };
        pub const main = fn(): i32 {
            let f = @field(Point, "make");
            let p: Point = .{ .x = 3 };
            return f() + @field(Point, "at")(&p, 2);
        };
    )") == 11);
}

TEST_CASE("`&@field(x, name)` with a computed name borrows the field itself, not a copy of it") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const bump = fn(n: &mut i32): void { n += 5; };
        const bump_named = fn(p: &mut Point, comptime name: []u8): void {
            bump(&mut @field(p, name));
        };
        const same = fn(p: &Point, comptime name: []u8): bool {
            return @intFromPtr(^*&@field(p, name)) == @intFromPtr(^p.y);
        };
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 1, .y = 2 };
            bump_named(&mut p, "y");
            return p.y + (if (same(&p, "y")) 10 else 0);
        };
    )") == 17);
}

TEST_CASE("`@TypeOf(@field(x, name))` leaves a later use of `x` reading `x`") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const read = fn(owner: &auto, comptime name: []u8): i32 {
            const T = @TypeOf(@field(owner, name));
            return @as(T, @field(owner, name));
        };
        const lent = fn(owner: &auto, comptime name: []u8): i32 {
            if comptime (@typeInfo(@TypeOf(@field(owner, name))) == .reference) {
                return 0;
            }
            return *&@field(owner, name);
        };
        pub const main = fn(): i32 {
            let p = Point{ .x = 30, .y = 4 };
            return read(&p, "x") + lent(&p, "y");
        };
    )") == 34);
}

TEST_CASE("Assigning a union's field through `@field` makes it the active one") {
    CHECK(helpers::compile_and_run(R"(
const U = union(enum) { label: u64, size: u32, none: void };
const set = fn(u: &mut U, comptime name: []u8, v: u32): void { @field(u, name) = v; };
pub const main = fn(): i32 {
    let mut u: U = .none;
    set(&mut u, "size", 7);
    let mut w: U = .{ .label = 1 };
    @field(w, "size") = 30;
    @field(w, "size") += 5;
    let first = match (u) { .size(|n|) => @intCast(i32, n), _ => 100 };
    let second = match (w) { .size(|n|) => @intCast(i32, n), _ => 100 };
    return first + second;
};
)") == 42);
}

} // namespace ghoti::tests
