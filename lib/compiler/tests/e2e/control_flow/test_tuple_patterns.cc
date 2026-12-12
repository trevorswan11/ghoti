#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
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

// `body` as the statements of a `main` over a tuple `t` and an optional pair `o`
[[nodiscard]] auto in_main(std::string_view body) -> std::string {
    return fmt::format(R"(
const Opt = union(enum) {{ some: i32, none: void }};
pub const main = fn(): i32 {{
    let t: struct {{ i32, bool }} = .{{ 1, true }};
    let o: struct {{ Opt, bool }} = .{{ .none, true }};
{}
    return 0;
}};
)",
                       body);
}

} // namespace

TEST_CASE("a match on a tuple takes its elements apart by position") {
    CHECK(helpers::compile_and_run(R"(
const Shape = union(enum) { circle: i32, square: i32, empty: void };
const classify = fn(t: struct { Shape, bool, i32 }): i32 {
    return match (t) {
        .{ .circle(|r|), true, _ } => r,
        .{ .circle(_), false, |n| } => n,
        .{ .square(|s|), _, 0..=9 } => s * 2,
        .{ .square(_), _, _ } => 50,
        .{ .empty, _, |n| } if n > 100 => 60,
        .{ .empty, _, _ } => 70,
    };
};
const nested = fn(t: struct { struct { u8, u8 }, [2]bool }): i32 {
    return match (t) {
        .{ .{ 0, |b| }, .{ true, _ } } => b,
        .{ .{ |a|, _ }, .{ _, true } } => a + 100,
        _ => 200,
    };
};

pub const main = fn(): i32 {
    if (classify(.{ .circle(7), true, 0 }) != 7) return 1;
    if (classify(.{ .circle(7), false, 9 }) != 9) return 2;
    if (classify(.{ .square(4), true, 3 }) != 8) return 3;
    if (classify(.{ .square(4), true, 30 }) != 50) return 4;
    if (classify(.{ .empty, false, 101 }) != 60) return 5;
    if (classify(.{ .empty, false, 1 }) != 70) return 6;
    if (nested(.{ .{ 0, 5 }, .{ true, false } }) != 5) return 7;
    if (nested(.{ .{ 3, 5 }, .{ false, true } }) != 103) return 8;
    if (nested(.{ .{ 3, 5 }, .{ false, false } }) != 200) return 9;
    let one: struct { i32 } = .{ 4 };
    return match (one) { .{ |x| } => x - 4 };
};
)") == 0);
}

TEST_CASE("a `let` destructures a tuple") {
    CHECK(helpers::compile_and_run(R"(
const Opt = union(enum) { some: i32, none: void };
const divmod = fn(a: u32, b: u32): struct { u32, u32 } { return .{ a / b, a % b }; };
const find = fn(found: bool): struct { Opt, i32 } {
    return if (found) .{ .some(5), 1 } else .{ .none, 2 };
};

pub const main = fn(): i32 {
    let .{ |q|, |r| } = divmod(17, 5);
    if (q != 3 or r != 2) return 1;

    let .{ .{ |a|, _ }, |c| } = .{ .{ 1, 2 }, 3 };
    if (a + c != 4) return 2;

    let .{ .some(|v|), |n| } = find(true) else return 3;
    if (v != 5 or n != 1) return 4;
    let .{ .some(|w|), _ } = find(false) else return 0;
    return w + 5;
};
)") == 0);
}

TEST_CASE("a capture by reference binds into a tuple's elements") {
    CHECK(helpers::compile_and_run(R"(
const Counter = struct { count: i32 };

pub const main = fn(): i32 {
    let mut t: struct { i32, Counter } = .{ 1, .{ .count = 10 } };
    match (t) {
        .{ |&mut n|, |&mut c| } => { n += 4; c.count *= 2; },
    }
    if (t.0 != 5 or t.1.count != 20) return 1;

    let .{ |&mut first|, |&second| } = t;
    first = second.count + 1;
    if (t.0 != 21) return 2;

    let r = &mut t;
    match (r) {
        .{ _, |&mut c| } => c.count = 3,
    }
    return t.1.count - 3;
};
)") == 0);
}

TEST_CASE("a written list of values is still matched value by value, a named tuple as one") {
    CHECK(helpers::compile_and_run(R"(
const Opt = union(enum) { some: i32, none: void };

pub const main = fn(): i32 {
    let mut a: Opt = .some(1);
    let mut b: Opt = .some(2);
    match (.{ a, b }) {
        .{ .some(|&mut x|), .some(|&mut y|) } => { x += 10; y += 20; },
        _ => {},
    }
    let written = match (.{ a, b }) {
        .{ .some(|x|), .some(|y|) } => x + y,
        _ => 0,
    };
    if (written != 33) return 1;

    let mut t = .{ a, b };
    match (t) {
        .{ .some(|&mut x|), _ } => x = 0,
        _ => {},
    }
    let copied = match (.{ a, t.0 }) {
        .{ .some(|x|), .some(|y|) } => x + y,
        _ => -1,
    };
    return copied - 11;
};
)") == 0);
}

TEST_CASE("a tuple matches at compile time") {
    CHECK(helpers::compile_and_run(R"(
const pick = fn(comptime t: struct { i32, bool }): i32 {
    return match comptime (t) {
        .{ |n|, true } => n,
        .{ _, false } => -1,
    };
};
const Ts = .{ i32, 7 };
const second = match (Ts) { .{ _, |n| } => n };

pub const main = fn(): i32 {
    const .{ |x|, |y| } = .{ 3, 4 };
    comptime { @assert(pick(.{ 9, true }) == 9 and pick(.{ 9, false }) == -1, "pick"); }
    return x + y + second - 14;
};
)") == 0);
}

TEST_CASE("a tuple pattern lists one pattern per element, by position") {
    const auto arity{first_error(in_main("    match (t) { .{ |a| } => { _ = a; }, }"),
                                 sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(arity);
    CHECK(arity->get_message() == "Pattern has 1 element, but the tuple has 2");

    const auto named{first_error(in_main("    match (t) { .{ .x = _, .y = _ } => {}, }"),
                                 sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(named);
    CHECK(named->get_message() == "A tuple pattern lists its elements by position");

    const auto shorthand{first_error(in_main("    let .{ .|a|, _ } = t;\n    _ = a;"),
                                     sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(shorthand);
    CHECK(shorthand->get_message() ==
          "A tuple pattern lists its elements by position; write `|a|` to bind this one");

    CHECK(first_error(in_main("    let .{ |a|, |b|, |c| } = t;\n    _ = a + c;\n    _ = b;"),
                      sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("a match on a tuple covers every value, with a witness for what's missing") {
    const auto missing{first_error(in_main("    match (o) {\n"
                                           "        .{ .some(_), _ } => {},\n"
                                           "        .{ .none, true } => {},\n"
                                           "    }"),
                                   sema::error::MISSING_FIELD)};
    REQUIRE(missing);
    CHECK(missing->get_message() ==
          "Match expression is non-exhaustive; missing: .{ .none, false }");

    const auto refutable{first_error(in_main("    let .{ .some(|v|), _ } = o;\n    _ = v;"),
                                     sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(refutable);
    CHECK(refutable->get_message() ==
          "This pattern can fail, so it needs an `else` or a `match`; missing: .{ .none, _ }");

    CHECK(first_error(in_main("    match (t) {\n"
                              "        .{ _, _ } => {},\n"
                              "        .{ 1, true } => {},\n"
                              "    }"),
                      sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("a range matches a tuple's element, in a bound tuple, a written list and a nested one") {
    CHECK(helpers::compile_and_run(R"(
const bound = fn(a: i32, b: i32): i32 {
    let t = .{ a, b };
    return match (t) {
        .{ 0..=9, 0..=9 } => 1,
        .{ 10..100, |y| } => y,
        _ => 3,
    };
};
const nested = fn(p: struct { i32, bool }, c: u8): i32 {
    return match (.{ p, c }) {
        .{ .{ 0..=9, true }, 'a'..='z' } => 1,
        .{ .{ 0..100, _ }, _ } => 2,
        .{ _, _ } => 3,
    };
};
const written = fn(b: i32): i32 {
    let mut a: i32 = 1;
    match (.{ a, b }) {
        .{ |&mut v|, 0..=9 } => { v = 7; },
        .{ _, _ } => {},
    }
    return a;
};

pub const main = fn(): i32 {
    if (bound(3, 4) != 1 or bound(50, 42) != 42 or bound(100, 4) != 3) return 1;
    if (nested(.{ 5, true }, 'q') != 1 or nested(.{ 5, true }, 'Q') != 2) return 2;
    if (nested(.{ 99, false }, 'q') != 2 or nested(.{ 100, true }, 'q') != 3) return 3;
    if (written(3) != 7 or written(30) != 1) return 4;
    return 0;
};
)") == 0);
}

TEST_CASE("ranges over a tuple's elements are covered element by element") {
    const auto missing{first_error(R"(
const pick = fn(t: struct { u8, bool }): i32 {
    return match (t) {
        .{ 0..=99, _ } => 1,
        .{ 100..=255, true } => 2,
    };
};
pub const main = fn(): i32 { return pick(.{ 1, true }); };
)",
                                   sema::error::MISSING_FIELD)};
    REQUIRE(missing);
    CHECK(missing->get_message() ==
          "Match expression is non-exhaustive; missing: .{ 100..=255, false }");
}

TEST_CASE("an expression that is no pattern is rejected inside a tuple or variant pattern") {
    const auto in_tuple{first_error(in_main("    match (t) {\n"
                                            "        .{ 0..<100, _ } => {},\n"
                                            "        _ => {},\n"
                                            "    }"),
                                    sema::error::ILLEGAL_MATCH_PATTERN)};
    REQUIRE(in_tuple);
    CHECK(in_tuple->get_message() == "Unmatchable expression 'binary' used as a pattern");

    CHECK(first_error(in_main("    match (o) {\n"
                              "        .{ .some(1 + 2), _ } => {},\n"
                              "        _ => {},\n"
                              "    }"),
                      sema::error::ILLEGAL_MATCH_PATTERN));
}

} // namespace ghoti::tests
