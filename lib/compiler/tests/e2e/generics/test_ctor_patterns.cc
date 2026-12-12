#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view CTORS{R"(
    const Option = builtin.Option;
    const Result = builtin.Result;
    const Vec = fn(comptime T: type, comptime n: usize): type { return struct { xs: [n]T }; };
    const Box = fn(comptime T: type): type { return struct { v: T }; };
    const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
    const E = enum { bad };
    const F = enum { worse };
)"};

[[nodiscard]] auto with_ctors(std::string_view source) -> std::string {
    return std::string{CTORS} + std::string{source};
}

} // namespace

TEST_CASE("A type constructor called with `auto` takes any of its instances") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const or_else = fn(o: Option(auto), d: i32): i32 {
            if (o) |v| { return @intCast(v); }
            return d;
        };
        const width = fn(b: Box(auto)): i32 { return @intCast(@sizeOf(@TypeOf(b.v))); };
        pub const main = fn(): i32 {
            const a: Option(i64) = .some(5);
            const b: Option(u8) = .none;
            return or_else(a, 0) + or_else(b, 10) + width(Box(u16){ .v = 1 }) +
                   width(Box(u64){ .v = 1 });
        };
    )")) == 5 + 10 + 2 + 8);
}

TEST_CASE("A constructor pattern mixes `auto` with fixed types and values") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const ok_or = fn(r: Result(auto, E), d: i32): i32 { return if (r.is_ok()) 1 else d; };
        const four = fn(v: Vec(auto, 4)): usize { return v.xs.len; };
        const any_len = fn(v: Vec(auto, auto)): usize { return v.xs.len; };
        const left = fn(p: Pair(auto, bool)): i32 { return if (p.b) @intCast(p.a) else 0; };
        pub const main = fn(): i32 {
            const r: Result(f32, E) = .ok(1.0);
            const v4 = Vec(u8, 4){ .xs = .{ 1, 2, 3, 4 } };
            const v6 = Vec(i16, 6){ .xs = .{ 1, 2, 3, 4, 5, 6 } };
            const p = Pair(u8, bool){ .a = 9, .b = true };
            return ok_or(r, 0) + @as(i32, @intCast(four(v4) + any_len(v6))) + left(p);
        };
    )")) == 1 + 4 + 6 + 9);
}

TEST_CASE("Constructor patterns nest in each other and under views") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const count = fn(xs: []Option(auto)): usize {
            let mut n: usize = 0;
            for (xs) |x| { if (x.is_some()) { n += 1; } }
            return n;
        };
        const deep = fn(b: Box(Box(auto))): i32 { return @intCast(b.v.v); };
        const some = fn(o: &Option(auto)): bool { return o.is_some(); };
        const boxes = fn(b: Box([]auto)): usize { return b.v.len; };
        pub const main = fn(): i32 {
            const small = [_]Option(u8){ .some(1), .none, .some(3), .some(4) };
            const wide = [_]Option(u64){ .none, .some(7) };
            const bb = Box(Box(i64)){ .v = .{ .v = 9 } };
            const o: Option(i32) = .some(1);
            const xs = [_]u32{ 1, 2 };
            const bs = Box([]u32){ .v = &xs };
            const n = count(&small) * 10 + count(&wide) + boxes(bs);
            return @as(i32, @intCast(n)) + deep(bb) + @as(i32, if (some(&o)) 1 else 0);
        };
    )")) == 3 * 10 + 1 + 2 + 9 + 1);
}

TEST_CASE("A constructor pattern names the constructor through an alias, and binds the instance") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const Opt = builtin.Option;
        const inner = fn(o: Opt(auto)): usize { return @sizeOf(@TypeOf(o.unwrap())); };
        pub const main = fn(): i32 {
            const o: Option(u32) = .some(1);
            return @intCast(inner(o));
        };
    )")) == 4);
}

TEST_CASE("A constructor pattern as a return type infers the result and checks it") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const wrap = fn(x: auto): Option(auto) { return Option(@TypeOf(x)){ .some = x }; };
        const make = fn(x: i32): Box(auto) { return Box(i32){ .v = x }; };
        pub const main = fn(): i32 {
            const w = wrap(@as(u8, 7));
            comptime @assert(@TypeOf(w) == Option(u8));
            return @as(i32, w.unwrap()) + make(3).v;
        };
    )")) == 10);

    const auto found{helpers::type_check_diags(with_ctors(R"(
        const bad = fn(x: i32): Box(auto) { return x; };
        const use = fn(): void { _ = bad(1); };
    )"))};
    CHECK(found.message_contains(
        "'bad' returns 'i32', which doesn't match 'Box(auto)' (it isn't an instance of 'Box')"));
}

TEST_CASE("A constructor pattern's mismatch names the constructor or the argument") {
    const auto [source, message]{GENERATE(
        std::pair<std::string_view, std::string_view>{
            "const f = fn(b: Box(auto)): void { _ = b; }; const g = fn(): void { f(3); };",
            "Argument of type 'comptime_int' does not match parameter type 'Box(auto)' (it isn't "
            "an "
            "instance of 'Box')"},
        std::pair<std::string_view, std::string_view>{
            "const f = fn(p: Pair(auto, E)): void { _ = p; }; "
            "const g = fn(): void { f(Pair(i32, F){ .a = 1, .b = .worse }); };",
            "does not match parameter type 'Pair(auto, E)' (its argument 2 is 'F', not 'E')"},
        std::pair<std::string_view, std::string_view>{
            "const f = fn(v: Vec(auto, 4)): void { _ = v; }; "
            "const g = fn(): void { f(Vec(u8, 3){ .xs = .{ 1, 2, 3 } }); };",
            "does not match parameter type 'Vec(auto, 4)' (its argument 2 is '3', not '4')"},
        std::pair<std::string_view, std::string_view>{
            "const f = fn(xs: []Box(auto)): void { _ = xs; }; const g = fn(): void { "
            "const bs = [_]Pair(i32, i32){ .{ .a = 1, .b = 2 } }; f(&bs); };",
            "(it isn't an instance of 'Box')"})};
    const auto found{helpers::type_check_diags(with_ctors(source))};
    CHECK(found.message_contains(message));
}

TEST_CASE("A constructor pattern's argument left off is its default for each instance (#869)") {
    CHECK(helpers::compile_and_run(R"(
        const Vec = fn(comptime T: type, comptime n: usize = 4): type { return struct { xs: [n]T }; };
        const Buf = fn(comptime T: type, comptime n: usize = @sizeOf(T)): type {
            return struct { xs: [n]T };
        };
        const four = fn(v: Vec(auto)): usize { return v.xs.len; };
        const any = fn(v: Vec(auto, auto)): usize { return v.xs.len; };
        const own_size = fn(b: Buf(auto)): usize { return b.xs.len; };
        pub const main = fn(): i32 {
            const a = Vec(u8){ .xs = .{ 1, 2, 3, 4 } };
            const b = Vec(u8, 7){ .xs = .{ 1, 2, 3, 4, 5, 6, 7 } };
            const c = Buf(u16){ .xs = .{ 1, 2 } };
            return @intCast(four(a) + any(b) * 10 + own_size(c));
        };
    )") == 4 + 70 + 2);

    const auto [source, message]{GENERATE(
        std::pair<std::string_view, std::string_view>{
            "const f = fn(v: Vec(auto)): void { _ = v; }; "
            "const g = fn(): void { f(Vec(u8, 7){ .xs = .{ 1, 2, 3, 4, 5, 6, 7 } }); };",
            "(its argument 2 is '7', not its default '4')"},
        std::pair<std::string_view, std::string_view>{
            "const f = fn(b: Buf(auto)): void { _ = b; }; "
            "const g = fn(): void { f(Buf(u8, 3){ .xs = .{ 1, 2, 3 } }); };",
            "(its argument 2 is '3', not its default '1')"})};
    const auto found{helpers::type_check_diags(std::string{R"(
        const Vec = fn(comptime T: type, comptime n: usize = 4): type { return struct { xs: [n]T }; };
        const Buf = fn(comptime T: type, comptime n: usize = @sizeOf(T)): type {
            return struct { xs: [n]T };
        };
    )"} + std::string{source})};
    CHECK(found.message_contains(message));
}

TEST_CASE("An untyped literal given to a constructor pattern takes the instance it settles on") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const Cell = fn(comptime T: type = u32): type { return struct { v: T }; };
        const or9 = fn(o: Option(auto)): i32 { return o.unwrap_or(9); };
        const width = fn(b: Box(auto)): i32 { return b.v; };
        const cell = fn(c: Cell(auto)): usize { return @sizeOf(@TypeOf(c.v)); };
        const deep = fn(b: Box(Option(auto))): i32 { return if (b.v.is_some()) 1 else 2; };
        const none = fn(): Option(auto) { return .none; };
        const made = fn(x: u32): Cell(auto) { return .{ .v = x }; };
        pub const main = fn(): i32 {
            comptime @assert(@TypeOf(none()) == Option(comptime_int));
            const n = or9(.none) + or9(.some(5)) * 10 + width(.{ .v = 40 }) + deep(.{ .v = .none });
            return n + @as(i32, @intCast(cell(.{ .v = 1 }) * 10 + made(3).v));
        };
    )")) == 9 + 50 + 40 + 2 + 40 + 3);

    const auto found{helpers::type_check_diags(with_ctors(R"(
        const f = fn(v: Vec(auto, auto)): usize { return v.xs.len; };
        const g = fn(): void { _ = f(.{ .xs = .{ 1, 2 } }); };
    )"))};
    CHECK(found.message_contains("an untyped literal doesn't say what argument 2 of "
                                 "'Vec(auto, auto)' is; write the instance's type before it"));
}

TEST_CASE("A constructor pattern parameter takes a default") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const Seeded = struct {
            v: u64,
            pub const new = fn(seed: u64): Seeded { return .{ .v = seed + 1 }; };
        };
        const Plain = struct {
            v: u64,
            pub const new = fn(): Plain { return .{ .v = 7 }; };
        };
        const init = fn(comptime T: type, seed: Option(auto)): T {
            if comptime (@typeInfo(@TypeOf(T.new)).function.params.len == 1) {
                return T.new(seed.unwrap_or(0));
            }
            return T.new();
        };
        const make = fn(comptime T: type, seed: Option(auto) = .none): T {
            return init(T, seed);
        };
        const or3 = fn(o: Option(auto) = .some(3)): i32 { return o.unwrap_or(9); };
        pub const main = fn(): i32 {
            const seed: Option(u64) = .some(20);
            const v = make(Seeded).v + make(Seeded, .some(10)).v + init(Seeded, seed).v + make(Plain).v;
            return @as(i32, @intCast(v)) + or3() * 10;
        };
    )")) == 1 + 11 + 21 + 7 + 30);
}

TEST_CASE("A method of an `Option(comptime_int)` runs at compile time from runtime code") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const or7 = fn(comptime o: Option(comptime_int)): i32 { return o.unwrap_or(7); };
        const get = fn(comptime o: Option(comptime_int)): i32 { return o.unwrap(); };
        pub const main = fn(): i32 { return or7(.none) + get(.some(90)); };
    )")) == 97);
}

TEST_CASE("An immutable binding typed by a constructor pattern takes its value's instance") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const G: Option(auto) = .some(@as(u16, 3));
        const NONE: Option(auto) = .none;
        pub const main = fn(): i32 {
            const a: Option(auto) = .none;
            let b: Option(auto) = .none;
            const x: u8 = 4;
            let c: Option(auto) = Option(u8){ .some = x };
            let d: Box(auto) = Box(i32){ .v = 7 };
            comptime @assert(@TypeOf(G) == Option(u16) and @TypeOf(c) == Option(u8));
            comptime @assert(@TypeOf(a) == Option(comptime_int));
            return @as(i32, a.unwrap_or(1)) + b.unwrap_or(10) + c.unwrap_or(0) + d.v + G.unwrap_or(0) +
                   @as(i32, NONE.unwrap_or(100));
        };
    )")) == 1 + 10 + 4 + 7 + 3 + 100);

    const auto found{helpers::type_check_diags(with_ctors(R"(
        const f = fn(): void { const p: Box(auto) = Pair(i32, i32){ .a = 1, .b = 2 }; _ = p; };
    )"))};
    CHECK(found.message_contains(
        "a value of type 'Pair(i32, i32)' doesn't match 'Box(auto)' (it isn't an instance of "
        "'Box')"));
}

TEST_CASE("A defaulted argument reads an earlier constructor pattern parameter") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const g = fn(a: Option(auto) = .none, b: i32 = a.unwrap_or(4)): i32 {
            return a.unwrap_or(1) * 10 + b;
        };
        pub const main = fn(): i32 { return g() + g(.some(2)) * 2; };
    )")) == 14 + 22 * 2);
}

TEST_CASE("A member call settles a constructor pattern on its arguments' types") {
    CHECK(helpers::compile_and_run(with_ctors(R"(
        const width = fn(o: Option(auto)): usize { return @sizeOf(@TypeOf(o.unwrap_or(0))); };
        const ok = fn(r: Result(auto, E)): i32 { return if (r.is_ok()) 1 else 2; };
        const run = fn(x: u16): usize { return width(.some(x)); };
        const back = fn(x: u32): Option(auto) { return .some(x); };
        pub const main = fn(): i32 {
            comptime @assert(@TypeOf(back(1)) == Option(u32));
            const o: Option(auto) = .some(@as(u8, 3));
            comptime @assert(@TypeOf(o) == Option(u8));
            // `.err(.bad)` says nothing of `T`, which stays the fallback
            return @as(i32, @intCast(run(5) + width(.some(@as(u64, 1))) * 10)) + ok(.err(.bad)) * 50;
        };
    )")) == 2 + 80 + 100);
}

TEST_CASE("A constructor pattern is no field's, `let mut`'s or view's element type") {
    CHECK(helpers::raised(with_ctors(R"(
        const f = fn(): void { let mut b: Box(auto) = Box(i32){ .v = 1 }; b.v = 2; };
    )"),
                          sema::error::ILLEGAL_AUTO_USAGE));
    CHECK(helpers::raised(with_ctors(R"(
        const f = fn(): void { const bs: []Box(auto) = &.{}; _ = bs; };
    )"),
                          sema::error::ILLEGAL_AUTO_USAGE));
    CHECK(helpers::raised(with_ctors(R"(
        const S = struct { b: []Box(auto) };
        const f = fn(s: S): void { _ = s; };
    )"),
                          sema::error::ILLEGAL_AUTO_USAGE));
}

} // namespace ghoti::tests
