#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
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

TEST_CASE("Bit-packed fields read, write and initialize their bits") {
    const auto body{
        GENERATE(as<std::string_view>{},
                 "let mut p: Pair = .{ .a = n, .b = 5 }; p.b = 9; p.a += 1; "
                 "return @as(i32, p.a) + @as(i32, p.b);",
                 "let mut o: Outer = .{ .lo = 1, .in = .{ .x = 1, .y = 2 }, .f = true }; "
                 "o.in.y = 1; return @as(i32, o.in.x) + @as(i32, o.lo);",
                 "let mut p: Pair = .{ .a = n, .b = 1 }; let q: ^Pair = ^p; "
                 "return @as(i32, q.b);",
                 "let w: Word = .{ .whole = 0x1234 }; return @as(i32, w.low);",
                 "const p: Pair = .{ .a = 5, .b = 5 }; return @as(i32, @bitCast(u8, p));")};
    const auto outcome{built_source(fmt::format(R"(
        const Pair = packed struct {{ a: u3, b: u5 }};
        const Inner = packed struct {{ x: u2, y: u2 }};
        const Outer = packed struct {{ lo: u4, in: Inner, f: bool }};
        const Word = packed union {{ whole: u16, low: u8 }};
        pub const f = fn(n: u3): i32 {{ {} }};
    )",
                                                body))};
    CHECK(builds(outcome));
}

TEST_CASE("A bit-packed field written through a pointer keeps its neighbors") {
    const auto run{helpers::analyze_accepted(R"(
        const Pair = packed struct { a: u3, b: u5 };
        pub const f = fn(p: ^mut Pair): void { p.b = 3; };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("shl u8"));
    CHECK(gir.contains("and u8"));
    CHECK(gir.contains("or u8"));
}

TEST_CASE("A packed aggregate rejects what it can't lay out as bits") {
    SECTION("an ineligible field") {
        const auto run{helpers::analyze_rejected(
            "const S = struct { x: i32 }; const P = packed struct { s: S }; "
            "pub const f = fn(p: P): void { _ = p; };")};
        CHECK(only(run, sema::error::ILLEGAL_PACKED_FIELD));
    }

    SECTION("an aligned field") {
        const auto run{helpers::analyze_rejected("const P = packed struct { @[align(4)] x: u8 }; "
                                                 "pub const f = fn(p: P): void { _ = p; };")};
        CHECK(only(run, sema::error::ILLEGAL_PACKED_FIELD));
    }

    SECTION("a backing integer wider than the widest integer") {
        const auto run{helpers::analyze_rejected("const P = packed struct { a: u65535, b: u1 }; "
                                                 "pub const f = fn(p: P): void { _ = p; };")};
        CHECK(only(run, sema::error::ILLEGAL_PACKED_FIELD));
    }

    SECTION("a field's address") {
        const auto op{GENERATE(as<std::string_view>{}, "^p.a", "&p.a")};
        const auto run{helpers::analyze_rejected(
            fmt::format("const P = packed struct {{ a: u8 }}; pub const f = fn(): void {{ "
                        "let mut p: P = .{{ .a = 1 }}; _ = {}; }};",
                        op))};
        CHECK(only(run, sema::error::ILLEGAL_PACKED_FIELD_ADDRESS));
    }
}

TEST_CASE("`@cfg`-gated fields and C types resolve") {
    const auto program{GENERATE(as<std::string_view>{},
                                R"(
            const S = struct {
                a: i32,
                @cfg (true) { b: i64, c: u8 } else { b: i8 }
                d: bool,
            };
            pub const f = fn(s: S): i64 { return s.b + @as(i64, s.c); };
        )",
                                R"(
            const E = enum { a, @cfg (false) { b } else { c, d } };
            pub const f = fn(): i32 { return @backingInt(E.d); };
        )",
                                R"(
            const U = union(enum) { @cfg (true) { x: u32 } y: f32 };
            pub const f = fn(u: U): u32 { return u.x; };
        )",
                                R"(
            pub const f = fn(a: c_int, b: c_long): c_longlong {
                return @as(c_longlong, a) + @as(c_longlong, b);
            };
        )")};
    const auto outcome{built_source(program)};
    CHECK(builds(outcome));
}

TEST_CASE("Measuring a deeply nested type visits each level once") {
    // Measuring a level twice doubles the work per level, which would never finish at this depth
    constexpr usize DEPTH{60};
    std::string     source{"const S0 = struct { a: bool, b: u32 };"};
    for (usize i{1}; i <= DEPTH; ++i) {
        source += fmt::format("const U{0} = union(enum) {{ some: S{1}, none: void }};"
                              "const S{0} = struct {{ tag: u8, inner: U{0} }};",
                              i,
                              i - 1);
    }
    const auto run{helpers::analyze_accepted(
        fmt::format("{} pub const f = fn(): usize {{ return @sizeOf(S{}); }};", source, DEPTH))};
    CHECK(run.gir().contains("ret usize 248"));
}

TEST_CASE("Volatile memory is read and written") {
    const auto outcome{built_source(R"(
        const R = struct { a: i32, b: i32 };
        let mut g: volatile i32 = 10;
        let mut regs: volatile R = R{ .a = 1, .b = 2 };
        pub const f = fn(i: usize): i32 {
            let mut x: volatile i32 = 20;
            x = x + g;
            g += 2;
            let p: ^mut volatile i32 = ^mut x;
            *p = 99;
            regs.b = 4;
            let mut copy = g;
            copy += 1;
            return *p + regs.a + copy + @intCast(i32, i);
        };
    )")};
    CHECK(builds(outcome));
}

} // namespace ghoti::tests
