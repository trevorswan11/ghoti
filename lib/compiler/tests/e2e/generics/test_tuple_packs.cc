#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The first error of kind `code` that analyzing `src` reports
[[nodiscard]] auto first_error(std::string_view src, sema::error code)
    -> stdx::option<sema::diagnostic> {
    auto       found{helpers::analysis_diagnostics(src)};
    const auto at{std::ranges::find_if(
        found.errors, [&](const sema::diagnostic& d) { return d.get_error() == code; })};
    if (at == found.errors.end()) { return stdx::none; }
    return *at;
}

} // namespace

TEST_CASE("a pack's values are stored as a tuple and spread into a later call") {
    CHECK(helpers::compile_and_run(R"(
const Bound = fn(comptime F: type, comptime A: type): type { return struct { f: F, args: A }; };
const bind = fn(f: auto, args...): Bound(@TypeOf(f), @TypeOf(.{ args... })) {
    return .{ .f = f, .args = .{ args... } };
};
const sum3 = fn(a: i32, b: i32, c: i32): i32 { return a + b + c; };
const scale = fn(by: f64, n: i32): i32 { return @intFromFloat(by * @as(f64, @floatFromInt(n))); };

pub const main = fn(): i32 {
    let b = bind(sum3, 1, 2, 3);
    if (b.f(b.args...) != 6) return 1;
    let s = bind(scale, 2.5, 4);
    if (s.f(s.args...) != 10) return 2;
    if (b.args.len != 3 or s.args.0 != 2.5) return 3;
    return 0;
};
)") == 0);
}

TEST_CASE("a pack named as a value is the tuple of its values") {
    CHECK(helpers::compile_and_run(R"(
const keep = fn(args...): auto { return args; };
const first = fn(args...): auto { let saved = args; return saved.0; };
const tail = fn(args...): auto { let rest = args[1..]; return rest; };
const boxed = fn(args...): struct { i32, bool } { return args; };
const total = fn(comptime xs...): i32 { const t = xs; return t.0 + t.1; };

pub const main = fn(): i32 {
    let k = keep(1, true, 2.5);
    if (k.0 != 1 or !k.1 or k.2 != 2.5 or k.len != 3) return 1;
    if (first(7, 8) != 7) return 2;
    let t = tail(1, 2, 3);
    if (t.len != 2 or t.0 != 2 or t.1 != 3) return 3;
    let b = boxed(4, true);
    if (b.0 != 4 or !b.1) return 4;
    let e = keep();
    comptime { @assert(@TypeOf(e) == @Tuple(&.{}), "empty"); }
    return total(3, 4) - 7 + @as(i32, @intCast(e.len));
};
)") == 0);
}

TEST_CASE("a positional literal lists the values of the packs and tuples it spreads") {
    CHECK(helpers::compile_and_run(R"(
const wrap = fn(args...): auto { return .{ 0, args..., 9 }; };
const as_array = fn(args...): [3]i32 { return .{ args... }; };
const Types = fn(comptime Ts: type...): type { return @Tuple(&.{ Ts... }); };
const Second = fn(comptime xs...): type { const listed = .{ xs... }; return listed.1; };

pub const main = fn(): i32 {
    let w = wrap(5, 6);
    if (w.len != 4 or w.0 != 0 or w.1 != 5 or w.2 != 6 or w.3 != 9) return 1;
    let a = as_array(1, 2, 3);
    if (a[0] + a[1] + a[2] != 6) return 2;

    let t = .{ 1, 2, 3 };
    let wide: struct { i32, i32, i32, i32 } = .{ t..., 4 };
    let twice = .{ t..., t... };
    let from_tuple: [3]i32 = .{ t... };
    if (wide.3 != 4 or twice.len != 6 or twice.5 != 3 or from_tuple[1] != 2) return 3;

    comptime {
        @assert(Types(i32, bool) == struct { i32, bool }, "types");
        @assert(Types() == @Tuple(&.{}), "no types");
        @assert(Second(i32, bool) == bool, "second");
    }
    let x: Types(i32, bool) = .{ 4, true };
    return x.0 - 4;
};
)") == 0);
}

TEST_CASE("a tuple spreads wherever a pack does") {
    CHECK(helpers::compile_and_run(R"(
const add3 = fn(a: i32, b: i64, c: u8): i64 { return a + b + c; };
const count = fn(args...): usize { return args.len; };
const via = fn(f: fn(a: i32, b: i32): i32, args...): i32 { return f(args...); };
const add = fn(a: i32, b: i32): i32 { return a + b; };
const forward = fn(args...): i32 { let t = args; return add(t...); };
const Point = struct {
    x: i32,
    y: i32,
    pub const of = fn(x: i32, y: i32): Point { return .{ .x = x, .y = y }; };
    pub const shifted = fn(&self, dx: i32, dy: i32): i32 { return self.x + dx + self.y + dy; };
};

pub const main = fn(): i32 {
    let typed: struct { i32, i64, u8 } = .{ 1, 2, 3 };
    if (add3(typed...) != 6 or forward(1, 2) != 3) return 1;
    let t = .{ 1, 2 };
    let none = .{};
    if (count(t..., 4, t...) != 5 or count(none...) != 0) return 2;

    let mut pair = .{ 1, 2 };
    pair.1 = 40;
    if (via(add, pair...) != 41) return 3;
    let held: fn(a: i32, b: i32): i32 = add;
    if (held(pair...) != 41) return 4;

    let p = Point.of(t...);
    if (p.shifted(t...) != 6) return 5;
    const known = .{ 20, 22 };
    comptime { @assert(add(known...) == 42, "known"); }
    return 0;
};
)") == 0);
}

TEST_CASE("only a pack or a tuple spreads") {
    const auto array{first_error(R"(
const g = fn(a: i32, b: i32): i32 { return a + b; };
pub const main = fn(): i32 {
    let arr: [2]i32 = .{ 1, 2 };
    return g(arr...);
};
)",
                                 sema::error::PACK_EXPANSION_MISPLACED)};
    REQUIRE(array);
    CHECK(array->get_message() == "'...' may only expand a parameter pack or a tuple");

    CHECK(first_error(R"(
pub const main = fn(): i32 {
    let n: i32 = 1;
    let t = .{ n... };
    return t.len;
};
)",
                      sema::error::PACK_EXPANSION_MISPLACED));

    CHECK(first_error(R"(
const g = fn(a: i32): i32 { return a; };
pub const main = fn(): i32 {
    let t = .{ 1, 2 };
    return g(t...);
};
)",
                      sema::error::ARITY_MISMATCH));

    const auto listed{first_error(R"(
const f = fn(args...): i32 {
    return match (.{ args... }) { _ => 0 };
};
pub const main = fn(): i32 { return f(1, 2); };
)",
                                  sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(listed);
    CHECK(listed->get_message() ==
          "A match on several values lists each one, so it can't spread a pack; bind them first, "
          "as in `let t = .{ rest... };`");
}

} // namespace ghoti::tests
