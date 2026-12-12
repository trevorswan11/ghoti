#include <filesystem>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "ghoti/test_fixtures.h"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Runs `source` linked against the C fixtures in `tests/ffi/cabi.c`
[[nodiscard]] auto run_against_c(std::string_view source) -> u32 {
    const std::filesystem::path        fixture{GHOTI_CABI_FIXTURE};
    std::vector<std::filesystem::path> library_dirs{fixture.parent_path()};
    auto                               linker_opts{helpers::default_linker_options()};
    linker_opts.library_paths = library_dirs;
    return helpers::compile_and_run(source, {}, linker_opts);
}

} // namespace

TEST_CASE("tuples are returned, passed and stored") {
    CHECK(helpers::compile_and_run(R"(
const divmod = fn(a: u32, b: u32): struct { u32, u32 } {
    return .{ a / b, a % b };
};
const second = fn(t: struct { u32, u32 }): u32 { return t.1; };
const Holder = struct { pair: struct { i32, bool }, tail: [2]struct { u8, u8 } };

pub const main = fn(): i32 {
    let d = divmod(17, 5);
    if (d.0 != 3 or d.1 != 2 or second(d) != 2) return 1;

    let mut h: Holder = .{ .pair = .{ 7, true }, .tail = .{ .{ 1, 2 }, .{ 3, 4 } } };
    h.pair.0 += 1;
    h.tail[1].0 = 9;
    if (h.pair.0 != 8 or !h.pair.1 or h.tail[1].0 != 9 or h.tail[0].1 != 2) return 2;

    let nested = .{ .{ 1, 2 }, "hi", 3.5 };
    if (nested.0.1 != 2 or nested.1.len != 2 or nested.2 != 3.5) return 3;

    let copy = h.pair;
    h.pair.0 = 0;
    return copy.0 - 8;
};
)") == 0);
}

TEST_CASE("tuple elements are read and written by index and slice") {
    CHECK(helpers::compile_and_run(R"(
const sum3 = fn(t: struct { i32, i64, u8 }): i64 { return t[0] + t[1] + t[2]; };

pub const main = fn(): i32 {
    let mut t = .{ 1, 2, 3 };
    t[1] = 20;
    t.2 += 4;
    let r = &mut t;
    r.0 = 5;
    let s = t[1..];
    let u: struct { i32 } = t[..1];
    if (s.0 != 20 or s[1] != 7 or u.0 != 5 or r[2] != 7) return 1;
    if (t.len + s.len != 5) return 2;
    return @intCast(sum3(.{ 1, 2, 3 }) - 6);
};
)") == 0);
}

TEST_CASE("a tuple type is shared across modules and generic instances") {
    CHECK(helpers::compile_and_run(R"(
import "pairs.gh" as pairs;
const first = fn(x: auto): @TypeOf(x.0) { return x.0; };
const Box = fn(comptime T: type): type { return struct { held: struct { T, T } }; };

pub const main = fn(): i32 {
    let made: struct { i32, bool } = pairs.make();
    if (!pairs.check(.{ 7, true }) or !pairs.check(made)) return 1;
    let b: Box(u8) = .{ .held = .{ 3, 4 } };
    return first(made) + first(.{ 1, 2 }) + first(b.held) - 11;
};
)",
                                   {helpers::mock_file{"pairs.gh",
                                                       R"(
pub const make = fn(): struct { i32, bool } { return .{ 7, true }; };
pub const check = fn(t: struct { i32, bool }): bool { return t.0 == 7 and t.1; };
)",
                                                       "pairs"}}) == 0);
}

TEST_CASE("a tuple built by @Struct or @Tuple holds values like the written one") {
    CHECK(helpers::compile_and_run(R"(
const P = struct { i32, u8 };
const R = @Struct(@typeInfo(P).struct);
const Q = @Tuple(&.{ i32, u8 });

pub const main = fn(): i32 {
    let r: R = .{ 40, 2 };
    let q: Q = r;
    let p: P = q;
    let empty: @Tuple(&.{}) = .{};
    return p.0 + p.1 - 42 + @as(i32, @intCast(empty.len + @sizeOf(@TypeOf(empty))));
};
)") == 0);
}

TEST_CASE("an extern tuple crosses a C call with C layout") {
    CHECK(run_against_c(R"(
const S4 = extern struct { i16, i16 };
const MixDI = extern struct { f64, i64 };
extern("cabi_fixture", "check_S4") const check_S4: extern fn(v: S4): i32;
extern("cabi_fixture", "make_S4") const make_S4: extern fn(): S4;
extern("cabi_fixture", "bump_S4") const bump_S4: extern fn(v: S4): S4;
extern("cabi_fixture", "check_MixDI") const check_MixDI: extern fn(v: MixDI): i32;
extern("cabi_fixture", "bump_MixDI") const bump_MixDI: extern fn(v: MixDI): MixDI;

pub const main = fn(): i32 {
    if (check_S4(.{ -1111, 2222 }) != 1) return 1;
    let made = make_S4();
    if (made.0 != -1111 or made.1 != 2222) return 2;
    let bumped = bump_S4(made);
    if (bumped.0 != -1110 or bumped.1 != 2223) return 3;
    if (check_MixDI(.{ -3.75, 123456789012 }) != 1) return 4;
    let mixed = bump_MixDI(.{ -3.75, 123456789012 });
    if (mixed.0 != -2.75 or mixed.1 != 123456789013) return 5;
    return 0;
};
)") == 0);
}

TEST_CASE("a tuple impl in its interface's module runs for every arity") {
    CHECK(helpers::compile_and_run(R"(
import "count.gh" as count;

pub const main = fn(): i32 {
    let a = .{ 1, 2, 3 };
    let b: struct { bool } = .{ true };
    let e = .{};
    return @intCast(a.count() + b.count() + e.count() + count.of(.{ 1.5, "x" }) - 6);
};
)",
                                   {helpers::mock_file{"count.gh",
                                                       R"(
pub const Count = interface {
    pub const count = fn(&self): usize;
};
impl(Ts: type...) Count for struct { Ts... } {
    pub const count = fn(&self): usize { return Ts.len; };
}
pub const of = fn(t: impl Count): usize { return t.count(); };
)",
                                                       "count"}}) == 0);
}

} // namespace ghoti::tests
