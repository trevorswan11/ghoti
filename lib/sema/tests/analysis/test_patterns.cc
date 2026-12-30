#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    auto outcome{helpers::check_program(loader, "main.gh")};
    return outcome;
}

// The same GIR, or the same effects with values computed in another place
[[nodiscard]] auto builds(const helpers::build_check& outcome) -> bool { return outcome.built; }

[[nodiscard]] auto only(const helpers::analysis_run& run, sema::error code) -> bool {
    const auto codes{run.codes()};
    return !codes.empty() && std::ranges::all_of(codes, [&](sema::error c) { return c == code; });
}

} // namespace

TEST_CASE("Nested patterns and guards build") {
    const auto body{GENERATE(as<std::string_view>{},
                             "return match (p) { .{ .x = |x|, .y = |y| } if x == y => 1, "
                             ".{ .x = 0 } => 2, .{ .x = |x| } if x > 5 => 3, _ => 4 };",
                             "return match (u) { .a(|v|), .b(|v|) if v > 0 => v, _ => -1 };",
                             "return match (r) { .ok(.some(|v|)) => v, .ok(.none) => 1, _ => 0 };",
                             "return match (a) { .{ 1, |m|, _ } => m, _ => 0 };",
                             "return match (s) { \"ab\" => 1, .{ .len = 0 } => 2, _ => 3 };",
                             "return match (n) { lo..=hi => 1, 0 => 2, _ => 3 };",
                             "return match (p.x) { 0.. |v| => v, _ => 0 };")};
    const auto outcome{built_source(fmt::format(R"(
        const P = struct {{ pub x: i32, pub y: i32 }};
        const U = union(enum) {{ a: i32, b: i32 }};
        const O = union(enum) {{ some: i32, none: void }};
        const R = union(enum) {{ ok: O, err: u8 }};
        pub const f = fn(p: P, u: U, r: R, a: [3]i32, s: []u8, n: i32, lo: i32, hi: i32): i32 {{
            {}
        }};
    )",
                                                body))};
    CHECK(builds(outcome));
}

TEST_CASE("A destructuring checks its pattern and binds its names") {
    SECTION("an irrefutable one") {
        const auto outcome{built_source(R"(
            const P = struct { pub x: i32, pub y: i32 };
            pub const f = fn(p: P): i32 { let .{ .x = |a|, .y = |b| } = p; return a + b; };
        )")};
        CHECK(builds(outcome));
    }

    SECTION("a refutable one needs an `else`") {
        const auto run{helpers::analyze_rejected(R"(
            const U = union(enum) { a: i32, b: void };
            pub const f = fn(u: U): i32 { let .a(|v|) = u; return v; };
        )")};
        CHECK(only(run, sema::error::ILLEGAL_MATCH_PATTERN));
    }

    SECTION("an `else` that carries on") {
        const auto run{helpers::analyze_rejected(R"(
            const U = union(enum) { a: i32, b: void };
            pub const f = fn(u: U): i32 { let .a(|v|) = u else {}; return v; };
        )")};
        CHECK(only(run, sema::error::ILLEGAL_MATCH_PATTERN));
    }
}

TEST_CASE("A destructuring reports a field it can't take once") {
    const auto [source, expected]{GENERATE(
        std::tuple{"const .{ .x = |a|, .nope = |b| } = .{ .x = 1, .y = 2 };\n"
                   "pub const f = fn(): i32 { return a + b; };",
                   sema::error::UNKNOWN_FIELD},
        std::tuple{"const .{ .x = |a|, .|nope| } = .{ .x = 1, .y = 2 };\n"
                   "pub const f = fn(): i32 { return a + nope; };",
                   sema::error::UNKNOWN_FIELD},
        std::tuple{"const .{ .nope = |b| } = .{ .x = 1 };", sema::error::UNKNOWN_FIELD},
        std::tuple{"const P = struct { x: i32 };\n"
                   "pub const f = fn(p: P): i32 { let .{ .|x|, .|nope| } = p; return x + nope; };",
                   sema::error::UNKNOWN_FIELD},
        std::tuple{
            "const P = struct { x: i32 };\n"
            "pub const f = fn(p: P): i32 { let mut .{ .nope = |b| } = p; b += 1; return b; };",
            sema::error::UNKNOWN_FIELD},
        std::tuple{"const P = struct { x: i32 };\n"
                   "pub const f = fn(p: P): i32 { let .{ .nope = |&b| } = p; return b; };",
                   sema::error::UNKNOWN_FIELD},
        std::tuple{"const P = struct { x: i32 };\nconst Q = struct { p: P };\n"
                   "pub const f = fn(q: Q): i32 { let .{ .p = .{ .nope = |b| } } = q; return b; };",
                   sema::error::UNKNOWN_FIELD},
        std::tuple{"const .{ |a|, |b|, |c| } = .{ 1, 2 };\n"
                   "pub const f = fn(): i32 { return a + b + c; };",
                   sema::error::ILLEGAL_MATCH_PATTERN})};
    CAPTURE(source);
    CHECK(helpers::analyze_rejected(source).codes() == std::vector{expected});
}

TEST_CASE("An assignment inside a pattern is an error, whatever it is matched against") {
    const std::string_view type{GENERATE("struct { a: i32 }", "struct { i32 }", "[1]i32")};
    INFO(type);
    const auto source{fmt::format(
        "pub const f = fn(v: {}): u8 {{ return match (v) {{ .{{ 0 = 0 }} => 0, _ => 1 }}; }};",
        type)};
    CHECK(helpers::raised(source, sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("A capture's pattern that can fail is told apart from a `let` that can add an else") {
    static constexpr auto CAPTURE{sema::error::REFUTABLE_CAPTURE_PATTERN};
    const auto [body, expected]{GENERATE(
        std::tuple{"let .a(|v|) = u; return v;", sema::error::ILLEGAL_MATCH_PATTERN},
        std::tuple{"if (o) |.a(|v|)| { return v; } return 0;", CAPTURE},
        std::tuple{"while (o) |.a(|v|)| { return v; } return 0;", CAPTURE},
        std::tuple{"if (r) |_| {} else |.a(|v|)| { return v; } return 0;", CAPTURE},
        std::tuple{"for (us) |.a(|v|)| { return v; } return 0;", CAPTURE},
        std::tuple{"const g = fn(): builtin.Result(i32, U) { errdefer |.a(|v|)| { _ = v; } "
                   "return .{ .ok = 1 }; }; _ = g(); return 0;",
                   CAPTURE})};
    CAPTURE(body);
    const auto run{helpers::analyze_rejected(fmt::format(R"(
        const U = union(enum) {{ a: i32, b: void }};
        const Opt = union(enum) {{ some: U, none: void }};
        impl builtin.Unwrappable for Opt {{
            const Output = U;
            const Residual = void;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? U, void) {{
                return match (self) {{
                    .some(|&mut? v|) => .{{ .@"continue" = v }},
                    .none => .{{ .@"break" = {{}} }},
                }};
            }};
        }}
        const Res = union(enum) {{ ok: i32, err: U }};
        impl builtin.Unwrappable for Res {{
            const Output = i32;
            const Residual = U;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, U) {{
                return match (self) {{
                    .ok(|&mut? v|) => .{{ .@"continue" = v }},
                    .err(|e|) => .{{ .@"break" = e }},
                }};
            }};
        }}
        pub const f = fn(u: U, o: Opt, r: Res, us: [2]U): i32 {{ {} }};
    )",
                                                         body))};
    CHECK(std::ranges::contains(run.codes(), expected));
}

TEST_CASE("A match on a type picks its arm in a runtime body") {
    SECTION("the arm it picks") {
        const auto outcome{built_source(R"(
            const T = i64;
            pub const f = fn(): i32 { return match (T) { i32 => 1, i64 => 2, _ => 9 }; };
        )")};
        CHECK(builds(outcome));
    }

    SECTION("the rules it follows") {
        const auto body{GENERATE(as<std::string_view>{},
                                 "i32 => 1, bool => 2",
                                 "5 => 1, _ => 0",
                                 "i32 |x| => 1, _ => 0")};
        const auto run{helpers::analyze_rejected(fmt::format(
            "const T = i32; pub const f = fn(): i32 {{ return match (T) {{ {} }}; }};", body))};
        CHECK(only(run, sema::error::ILLEGAL_MATCH_PATTERN));
    }
}

TEST_CASE("A union tagged by an enum converts to that enum") {
    const auto outcome{built_source(R"(
        const K = enum : u8 { a = 3, b = 7, c = 9 };
        const U = union(K) { c: bool, a: i32, b: u8 };
        pub const f = fn(u: U): K { let k: K = u; return k; };
    )")};
    CHECK(builds(outcome));

    const auto run{
        helpers::analyze_rejected("const K = enum { a, b }; const U = union(K) { a: i32 }; "
                                  "pub const f = fn(u: U): void { _ = u; };")};
    CHECK(only(run, sema::error::ILLEGAL_UNION_TAG));
}

TEST_CASE("A `for` capture by reference aliases the element it reaches") {
    const auto body{GENERATE(as<std::string_view>{},
                             "for (arr) |&mut e| { e *= 2; }",
                             "for (arr) |^mut e| { *e += 1; }",
                             "for (s, 0..) |&mut e, i| { if (i > 0) { e = 7; } }",
                             "for (arr) |&e| { total += e; }")};
    const auto outcome{built_source(fmt::format(R"(
        pub const f = fn(s: []mut i32): i32 {{
            let mut arr = [3]i32{{1, 2, 3}};
            let mut total: i32 = 0;
            {}
            return total + arr[0] + arr[2];
        }};
    )",
                                                body))};
    CHECK(builds(outcome));
}

TEST_CASE("A capture by reference writes compile-time memory") {
    const auto body{GENERATE(as<std::string_view>{},
                             "let mut a = [_]i32{1, 2, 3}; for (a) |&mut e| { e *= 2; } "
                             "return a[0] + a[2];",
                             "let mut a = [_]i32{1, 2, 3}; for (a) |^mut e| { *e += 1; } "
                             "return a[2];",
                             "let mut u: U = .{ .a = 4 }; match (u) { .a(|&mut x|) => { x = 9; }, "
                             ".b => {} } return match (u) { .a(|x|) => x, .b => 0 };",
                             "let mut p: P = .{ .x = 1, .y = 2 }; match (p) { .{ .y = |&mut y| } "
                             "=> { y = 5; } } return p.y;",
                             "const v: i32 = 3; return match (v) { 3 |&x| => x + 1, _ => 0 };")};
    const auto outcome{built_source(fmt::format(R"(
        const U = union(enum) {{ a: i32, b: void }};
        const P = struct {{ x: i32, y: i32 }};
        const t = fn(): i32 {{ {} }};
        const r = t();
        pub const f = fn(): i32 {{ return r; }};
    )",
                                                body))};
    CHECK(builds(outcome));
}

TEST_CASE("A `for` capture by reference needs storage it may alias") {
    SECTION("a temporary") {
        const auto iterable{GENERATE(as<std::string_view>{}, "0..3", "[_]i32{1, 2}")};
        const auto run{helpers::analyze_rejected(
            fmt::format("pub const f = fn(): void {{ for ({}) |&e| {{ _ = e; }} }};", iterable))};
        CHECK(only(run, sema::error::ILLEGAL_RVALUE_CAPTURE));
    }

    SECTION("an immutable array") {
        const auto run{
            helpers::analyze_rejected("pub const f = fn(): void { let arr = [_]i32{1, 2}; "
                                      "for (arr) |^mut e| { _ = e; } };")};
        CHECK(only(run, sema::error::ASSIGNMENT_TO_CONST));
    }

    SECTION("a `mut?` capture of a plain slice") {
        const auto run{helpers::analyze_rejected(
            "pub const f = fn(s: []i32): void { for (s) |&mut? e| { _ = e; } };")};
        CHECK(only(run, sema::error::ILLEGAL_POLY_MUTABILITY));
    }

    SECTION("a match capture of an immutable element") {
        const auto run{
            helpers::analyze_rejected("pub const f = fn(): void { let arr = [3]i32{1, 2, 3}; "
                                      "match (arr[1]) { 2 |&mut v| => { v = 3; }, _ => {} } };")};
        CHECK(only(run, sema::error::ASSIGNMENT_TO_CONST));
    }
}

} // namespace ghoti::tests
