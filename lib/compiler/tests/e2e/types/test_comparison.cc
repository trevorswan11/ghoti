#include <algorithm>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// A struct with hand-written comparison impls, ordered by `x` then `y`
constexpr auto POINT{R"(
const Point = struct { x: i32, y: i32 };
impl builtin.PartialEquatable for Point {
    pub const eq = fn(&self, other: &Point): bool { return self.x == other.x and self.y == other.y; };
}
impl builtin.Equatable for Point {}
impl builtin.PartialComparable for Point {}
impl builtin.Comparable for Point {
    pub const cmp = fn(&self, other: &Point): builtin.Order {
        const by = fn(a: i32, b: i32): builtin.Order {
            if (a < b) return .lt;
            if (a > b) return .gt;
            return .eq;
        };
        return by(self.x, other.x).then(by(self.y, other.y));
    };
}
)"};

} // namespace

TEST_CASE("struct operators call the comparison interfaces") {
    CHECK(helpers::compile_and_run(std::string{POINT} + R"(
        pub const main = fn(): i32 {
            let a = Point{ .x = 1, .y = 2 };
            let b = Point{ .x = 1, .y = 3 };
            if (!(a == a) or a == b or !(a != b)) return 1;
            if (!(a < b) or !(a <= b) or !(b > a) or !(b >= a) or a < a) return 2;
            if (a.max(b) != b or a.min(b) != a or b.clamp(a, a) != a) return 3;
            return 42;
        };
    )") == 42);
}

TEST_CASE("an untyped operand takes the other side's type") {
    CHECK(helpers::compile_and_run(std::string{POINT} + R"(
        pub const main = fn(): i32 {
            let a = Point{ .x = 1, .y = 2 };
            if (a != .{ .x = 1, .y = 2 }) return 1;
            if (!(.{ .x = 0, .y = 9 } < a)) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("branches of untyped operands take the other side's type") {
    CHECK(helpers::compile_and_run(std::string{POINT} + R"(
        const E = enum { a, b, c };
        const yes = fn(): bool { return true; };
        const one = fn(): i32 { return 1; };
        pub const main = fn(): i32 {
            let o: builtin.Option(u8) = .some(2);
            if (o != if (yes()) .some(2) else .none) return 1;
            if ((if (yes()) .some(2) else .none) != o) return 2;
            if (o != match (one()) { 1 => .some(2), _ => .none }) return 3;
            if (o != blk: { break :blk .some(2); }) return 4;
            if (!(o < if (yes()) .some(3) else .none)) return 5;
            if (o != if (yes()) (if (yes()) .some(2) else .none) else .none) return 6;
            if (o != l: loop { break :l .some(2); }) return 7;
            let e: E = .a;
            if (e != if (yes()) .a else .b) return 8;
            if ((match (one()) { 1 => .b, _ => .c }) == e) return 9;
            let p = Point{ .x = 1, .y = 2 };
            if (p != if (yes()) .{ .x = 1, .y = 2 } else .{ .x = 0, .y = 0 }) return 10;
            return 42;
        };
    )") == 42);
}

TEST_CASE("struct comparisons fold at compile time") {
    CHECK(helpers::compile_and_run(std::string{POINT} + R"(
        const less = Point{ .x = 0, .y = 0 } < Point{ .x = 0, .y = 1 };
        pub const main = fn(): i32 { return if (less) 42 else 1; };
    )") == 42);
}

TEST_CASE("slices and arrays compare element by element") {
    CHECK(helpers::compile_and_run(std::string{POINT} + R"(
        pub const main = fn(): i32 {
            let s: []u8 = "abc";
            let t: []u8 = "abd";
            let short: []u8 = "ab";
            if (s == t or !(s < t) or !(short < s) or !(s == s)) return 1;
            let x = [3]i32{ 1, 2, 3 };
            let y = [3]i32{ 1, 2, 4 };
            if (x == y or !(x < y)) return 2;
            let ps = [2]Point{ .{ .x = 1, .y = 1 }, .{ .x = 2, .y = 2 } };
            let qs = [2]Point{ .{ .x = 1, .y = 1 }, .{ .x = 2, .y = 3 } };
            if (ps == qs or !(ps < qs)) return 3;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a NaN element makes slices unequal and unordered") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let zero: f32 = 0.0;
            let nan = zero / zero;
            let a = [2]f32{ 1.0, nan };
            let b = [2]f32{ 1.0, nan };
            if (a == b) return 1;
            if (a < b or a > b or a <= b or a >= b) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("options and results compare with == and order an empty option first") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let some: builtin.Option(i32) = .some(3);
            let none: builtin.Option(i32) = .none;
            if (some != .some(3) or some == .some(4) or some == .none or none != .none) return 1;
            if (!(none < some) or !(some > none) or none != none) return 2;
            let ok: builtin.Result(u8, bool) = .ok(7);
            if (ok != .ok(7) or ok == .err(true)) return 3;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a struct without the interfaces can't be compared, and the error says how to fix it") {
    const auto found{helpers::analysis_diagnostics(R"(
        const S = struct { v: i32 };
        pub const main = fn(): i32 {
            let a = S{ .v = 1 };
            return if (a < a) 0 else 1;
        };
    )")};
    const auto at{std::ranges::find_if(found.errors, [](const auto& d) {
        return d.get_error() == sema::error::OPERATOR_TYPE_MISMATCH;
    })};
    REQUIRE(at != found.errors.end());
    REQUIRE(at->get_notes().size() == 1);
    CHECK(at->get_notes()[0].text == "add `impl std.cmp.PartialComparable for S`, or derive it");
}

TEST_CASE("the language's types implement the comparison interfaces by their operators") {
    helpers::expect_accepted(R"(
        const Color = enum { red, blue };
        const check = fn(): void {
            if comptime (!@implements(i32, builtin.Comparable)) @compileError("i32");
            if comptime (!@implements(bool, builtin.Comparable)) @compileError("bool");
            if comptime (!@implements(Color, builtin.Comparable)) @compileError("enum");
            if comptime (!@implements(^i32, builtin.Equatable)) @compileError("pointer");
            if comptime (!@implements(f64, builtin.PartialComparable)) @compileError("f64 partial");
            if comptime (@implements(f64, builtin.Equatable)) @compileError("f64 isn't Equatable");
            if comptime (!@implements([]u8, builtin.Comparable)) @compileError("slice");
            if comptime (!@implements([4]f32, builtin.PartialEquatable)) @compileError("array");
            if comptime (@implements([4]f32, builtin.Comparable)) @compileError("float array");
            if comptime (!@implements(type, builtin.Equatable)) @compileError("type");
            if comptime (@implements(type, builtin.PartialComparable)) @compileError("type order");
        };
    )");
}

TEST_CASE("enums order by their values, as their comparison interfaces say") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { a, b, c };
        const S = enum : i8 { lo = -5, hi = 3 };
        const Wide = enum : u8 { x = 0, y = 200, _ };
        const folded = (E.a < E.c) and !(S.hi < S.lo);
        pub const main = fn(): i32 {
            if comptime (!folded) return 1;
            let p: E = .a;
            let q: E = .c;
            if (!(p < q) or p >= q or !(q > .b)) return 2;
            let lo: S = .lo;
            let hi: S = .hi;
            if (!(lo < hi)) return 3;
            let y: Wide = .y;
            let past: Wide = @fromBackingInt(250);
            if (!(y < past)) return 4;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a derive on an enum gives it the interfaces' methods") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const Level = enum : u8 { low = 1, high = 9, _ };
        pub const main = fn(): i32 {
            let a: Level = .low;
            let b: Level = .high;
            return if (a.max(b) == b and a.cmp(&b) == .lt and b.clamp(a, a) == a) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("an element copied out of a mutable array keeps its type's impls") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const V = struct { a: u32 };
        const Named = interface { pub const name = fn(&self): u32; };
        impl Named for V { pub const name = fn(&self): u32 { return self.a * 10; }; }
        pub const main = fn(): i32 {
            let mut vs = [_]V{ .{ .a = 1 }, .{ .a = 2 } };
            let p = vs[0];
            if (p != .{ .a = 1 } or vs[1] <= p) return 1;
            if (p.name() != 10 or vs[1].max(p).a != 2) return 2;
            return 42;
        };
    )") == 42);
}

} // namespace ghoti::tests
