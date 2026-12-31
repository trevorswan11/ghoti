#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// `w` says which type a list was made for, as its size, beside what it was given
constexpr std::string_view DECLS{R"(
const Bad = enum { empty };
const List = fn(comptime T: type): type {
    return struct { n: i32, pub const w = fn(&self): i32 { return self.n * 10 + @intCast(i32, @sizeOf(T)); }; };
};
const gather = fn(comptime C: type = List(u8), n: i32): builtin.Result(C, Bad) { return .ok(.{ .n = n }); };
const parse = fn(comptime T: type, comptime BASE: i32 = 10, s: i32): builtin.Result(T, Bad) {
    return .ok(@intCast(T, s * BASE));
};
const both = fn(comptime A: type, comptime B: type, n: u8): i32 {
    return @intCast(i32, @sizeOf(A) + @sizeOf(B)) + n;
};
const ordered = fn(comptime T: type = Bad2, n: i32): T where T: builtin.Copy { _ = n; return undefined; };
@[move_only] const Bad2 = struct { n: i32 };
const S = struct {
    k: i32,
    pub const m = fn(&self, comptime T: type = u8, comptime N: usize = @sizeOf(T) * 4, x: i32): i32 {
        return self.k + @intCast(i32, N) + x;
    };
};
const I = interface {
    Item: type;
    pub const next = fn(&self): Item;
    pub const all = fn(&self, comptime C: type = List(@This().Item), n: i32): C { return .{ .n = n }; };
};
impl I for S { const Item = u16; pub const next = fn(&self): u16 { return 1; }; }
const V = fn(comptime T: type = u16, comptime N: usize = 1): type { return struct { xs: [N]T }; };
)"};

[[nodiscard]] auto source(std::string_view body) -> std::string {
    return fmt::format("{}\npub const main = fn(): i32 {{ {} }};\n", DECLS, body);
}

} // namespace

TEST_CASE("A leading `comptime` parameter is written, then what the result is used as, then its "
          "default (#1825)") {
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"let l = gather(1)!; return l.w();", 11},
        {"let l: List(u32) = gather(1)!; return l.w();", 14},
        {"let l = gather(List(u16), 1)!; return l.w();", 12},
        {"return gather(1)!.w();", 11},
        {"return gather(1).unwrap().w();", 11},
        {"const g = fn(): builtin.Result(List(u32), Bad) { return gather(1); }; return g()!.w();",
         14},
        {"const g = fn(l: List(u32)): i32 { return l.w(); }; return g(gather(1)!);", 14},
        {"const g = fn(l: auto): i32 { return l.w(); }; return g(gather(1)!);", 11},
        {"let mut l = gather(1)!; l = gather(2)!; return l.w();", 21},
        {"const N = comptime_list(); return N;", 14},
        // As many as are written are the first ones
        {"let n: u32 = parse(2)!; return @intCast(i32, n);", 20},
        {"let n = parse(u32, 2)!; return @intCast(i32, n);", 20},
        {"let n = parse(u32, 16, 2)!; return @intCast(i32, n);", 32},
        // A later default reads an earlier parameter, however that was settled
        {"let s: S = .{ .k = 3 }; return s.m(2);", 9},
        {"let s: S = .{ .k = 3 }; return s.m(u16, 2);", 13},
        {"let s: S = .{ .k = 3 }; return s.m(u16, 1, 2);", 6},
        {"let s: S = .{ .k = 3 }; let l = s.all(1); return l.w();", 12},
        {"let s: S = .{ .k = 3 }; let l: List(u32) = s.all(1); return l.w();", 14},
        {"return @intCast(i32, @sizeOf(V()) * 10 + @sizeOf(V(u8, 8)));", 28},
    }))};
    CAPTURE(body);
    CHECK(
        helpers::compile_and_run(
            source(body) +
            "const comptime_list = fn(): i32 { let l: List(u32) = gather(1)!; return l.w(); };") ==
        gives);
}

TEST_CASE("What a call that leaves leading arguments off lacks is named") {
    const auto [body, message]{GENERATE(table<std::string_view, std::string_view>({
        {"let n = parse(2)!; _ = n; return 0;",
         "cannot infer `T` of `parse` here; write it first, as in `parse(T, s)`, or give the "
         "result a type"},
        {"return both(u8, 5);",
         "`both` takes `A` and `B` first, and only `A` is given here; `B` has no default"},
        {"let l: List(u32) = gather(1).unwrap(); return l.w();",
         "Cannot assign 'List(u8)' to 'List(u32)'"},
        {"let x = ordered(1); _ = x; return 0;", "'ordered' requires 'Bad2: Copy'"},
    }))};
    CAPTURE(body);
    const auto found{helpers::analysis_diagnostics(source(body))};
    REQUIRE(!found.errors.empty());
    CHECK(UNWRAP(found.errors[0].get_message()) == message);
}

TEST_CASE("A type that came from a default says so, and how to say another") {
    const auto found{helpers::analysis_diagnostics(
        source("let l: List(u32) = gather(1).unwrap(); return l.w();"))};
    REQUIRE(found.errors.size() == 1);
    const auto& error{found.errors[0]};
    REQUIRE(error.get_notes().size() == 1);
    CHECK(error.get_notes()[0].text ==
          "`C` is 'List(u8)' here by its default, as `.unwrap()` hides where the result goes");
    REQUIRE(error.get_fixes().size() == 2);
    CHECK(error.get_fixes()[0].title == "Unwrap with `!`, which lets the result's type show");
    CHECK(error.get_fixes()[1].title == "Write `List(u32)` as the first argument");

    const auto bound{helpers::analysis_diagnostics(source("let x = ordered(1); _ = x; return 0;"))};
    REQUIRE(!bound.errors.empty());
    CHECK(std::ranges::any_of(bound.errors[0].get_notes(), [](const auto& note) {
        return note.text == "`T` is 'Bad2' here by its default";
    }));
}

TEST_CASE("An argument that lands on a leading parameter says which, and how to write the call") {
    const auto found{helpers::analysis_diagnostics(R"(
const read = fn(comptime T: type, comptime BASE: u8 = 10, s: []u8, opt: u8 = 0): T {
    return @intCast(T, s.len + BASE + opt);
};
pub const main = fn(): i32 { let s: []u8 = "abc"; let n = read(u32, s, 3); return @intCast(i32, n); };
)")};
    REQUIRE(found.errors.size() == 1);
    REQUIRE(found.errors[0].get_notes().size() == 1);
    CHECK(found.errors[0].get_notes()[0].text ==
          "this argument is for `BASE`; written in full, the call is `read(u32, BASE, s, 3)`");
}

TEST_CASE("What a call settled by its defaults gives is dropped once, wherever it goes") {
    constexpr std::string_view TRACKED{R"(
let mut log: i32 = 0;
const T = struct { d: i32 };
impl builtin.Drop for T { pub const drop = fn(&mut self): void { log = log * 10 + self.d; }; }
const make = fn(comptime C: type = T, d: i32): C { return .{ .d = d }; };
const may = fn(comptime C: type = T, d: i32): builtin.Result(C, i32) { return .ok(.{ .d = d }); };
const takes = fn(x: auto): void { _ = x; };
const lent = fn(x: &auto): void { _ = x; };
)"};
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"_ = make(1);", 1},
        {"_ = may(1);", 1},
        {"_ = may(1)!;", 1},
        {"let x = make(1); _ = &x;", 1},
        {"let x = may(1)!; _ = &x;", 1},
        {"_ = make(1).d;", 1},
        {"takes(make(1));", 1},
        {"lent(make(1));", 1},
        {"let mut x = make(2); x = make(1);", 21},
        {"_ = make(1); _ = make(T, 2);", 12},
        {"if (may(1)) |x| { log = x.d * 5; }", 51},
        {"match (may(1)) { .ok(|x|) => { log = x.d * 5; }, .err(_) => {}, }", 51},
        {"while (may(1)) |x| { log = x.d * 5; break; }", 51},
        {"_ = .{ make(1), 2 };", 1},
        {"let x = if (log == 0) make(1) else make(2); _ = &x;", 1},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}\npub const main = fn(): i32 {{ {{ {} }} return log; }};", TRACKED, body)) ==
          gives);
}

TEST_CASE("What a call writes is borrowed by the parameter it is for, whatever it leaves off") {
    constexpr std::string_view BORROWS{R"(
const pick = fn(comptime T: type = u8, comptime N: usize = 1, a: &i32, b: &i32): &i32 {
    _ = @sizeOf(T) + N;
    _ = a;
    return b;
};
const S = struct {
    k: i32,
    pub const at = fn(&self, comptime N: usize = 1, x: &i32): &i32 { _ = N; _ = x; return &self.k; };
};
)"};
    const auto gives{GENERATE("pick(&x, &y)", "pick(u16, &x, &y)", "pick(u16, 2, &x, &y)")};
    CAPTURE(gives);
    CHECK(helpers::compile_and_run(
              fmt::format("{}\npub const main = fn(): i32 {{ let x: i32 = 1; let y: i32 = 7;"
                          " let r = {}; return *r; }};",
                          BORROWS,
                          gives)) == 7);
    // The result borrows from what it was given
    CHECK(helpers::raised(
        fmt::format("{}\nconst out = fn(x: &i32): &i32 {{ let y: i32 = 7; return {}; }};\n"
                    "pub const main = fn(): i32 {{ let x: i32 = 1; return *out(&x); }};",
                    BORROWS,
                    std::string_view{gives} == "pick(&x, &y)" ? "pick(x, &y)" : "pick(u16, x, &y)"),
        sema::error::BORROW_OUTLIVED));
}

} // namespace ghoti::tests
