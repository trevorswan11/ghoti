#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SLOTS{R"(
    const Slot = struct { pub count: i32 };
    const O = union(enum) { none: void, some: Slot };
    const none: O = .none;
    const one: O = .{ .some = .{ .count = 1 } };
    const five: O = .{ .some = .{ .count = 5 } };
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(fmt::format("{}\n{}", SLOTS, body));
}

[[nodiscard]] auto diags(std::string_view body) -> helpers::resolve_result {
    return helpers::type_check_diags(fmt::format("{}\n{}", SLOTS, body));
}

} // namespace

TEST_CASE("A match on several values takes each apart") {
    SECTION("the motivating example, at runtime") {
        CHECK(run(R"(
            const pick = fn(ai: O, aj: O): i32 {
                return match (.{ ai, aj }) {
                    .{ _, .none } => 1,
                    .{ .none, .some } => 2,
                    .{ .some(|a|), .some(|b|) } if b.count > a.count => 3,
                    .{ .some, .some } => 4,
                };
            };
            pub const main = fn(): i32 {
                return pick(one, none) * 1000 + pick(none, five) * 100 + pick(one, five) * 10 +
                       pick(five, one) - 1234;
            };
        )") == 0);
    }

    SECTION("values of different types, with ranges and catch-alls") {
        CHECK(run(R"(
            const f = fn(n: u8, b: bool): u8 {
                return match (.{ n, b }) {
                    .{ 0, true } => 1,
                    .{ 0, false } => 2,
                    .{ 1..=9, _ } => 3,
                    .{ _, true } => 4,
                    .{ _, false } => 5,
                };
            };
            pub const main = fn(): i32 {
                if (f(0, true) != 1 or f(0, false) != 2 or f(5, true) != 3) return 1;
                return if (f(20, true) == 4 and f(20, false) == 5) 0 else 2;
            };
        )") == 0);
    }

    SECTION("floats, strings and alternatives") {
        CHECK(run(R"(
            const fl = fn(f: f64, n: u8): u8 {
                return match (.{ f, n }) {
                    .{ 1.5, 0 } => 1,
                    .{ _, 0 } => 2,
                    _ => 3,
                };
            };
            const str = fn(s: []u8, b: bool): u8 {
                return match (.{ s, b }) {
                    .{ "hi", true }, .{ "yo", false } => 1,
                    .{ "hi", false } => 2,
                    _ => 3,
                };
            };
            pub const main = fn(): i32 {
                if (fl(1.5, 0) != 1 or fl(2.5, 0) != 2 or fl(1.5, 1) != 3) return 1;
                if (str("hi", true) != 1 or str("yo", false) != 1) return 2;
                if (str("hi", false) != 2 or str("ho", true) != 3) return 3;
                return 0;
            };
        )") == 0);
    }

    SECTION("each value is evaluated once, left to right, before any test") {
        CHECK(run(R"(
            const tick = fn(t: &mut i32, d: i32): i32 { t = t * 10 + d; return d; };
            pub const main = fn(): i32 {
                let mut trace: i32 = 0;
                let r = match (.{ tick(&mut trace, 1), tick(&mut trace, 2), tick(&mut trace, 3) }) {
                    .{ 1, 2, 3 } => 7,
                    .{ _, _, _ } => 0,
                };
                return if (r == 7 and trace == 123) 0 else 1;
            };
        )") == 0);
    }

    SECTION("named values, with an omitted one a wildcard") {
        CHECK(run(R"(
            const f = fn(a: O, b: O): i32 {
                return match (.{ .left = a, .right = b }) {
                    .{ .left = .some(|x|), .right = .some(|y|) } => x.count * 10 + y.count,
                    .{ .right = .none } => -1,
                    _ => -2,
                };
            };
            pub const main = fn(): i32 {
                return if (f(one, five) == 15 and f(five, none) == -1 and f(none, one) == -2) 0
                       else 1;
            };
        )") == 0);
    }
}

TEST_CASE("A match on several values captures each where it lives") {
    SECTION("`&mut` captures write through to two locals") {
        CHECK(run(R"(
            pub const main = fn(): i32 {
                let mut x: O = .{ .some = .{ .count = 1 } };
                let mut y: O = .{ .some = .{ .count = 10 } };
                match (.{ x, y }) {
                    .{ .some(|&mut a|), .some(|&mut b|) } => { a.count += 1; b.count -= 1; },
                    _ => {},
                }
                return x.some.count * 100 + y.some.count - 209;
            };
        )") == 0);
    }

    SECTION("through reference parameters and struct fields") {
        CHECK(run(R"(
            const P = struct { pub x: i32, pub y: i32 };
            const through = fn(a: &mut O, b: &mut O): void {
                match (.{ a, b }) {
                    .{ .some(|&mut x|), .some(|&mut y|) } => { x.count *= 2; y.count *= 3; },
                    _ => {},
                }
            };
            pub const main = fn(): i32 {
                let mut a: O = .{ .some = .{ .count = 5 } };
                let mut b: O = .{ .some = .{ .count = 7 } };
                through(&mut a, &mut b);
                if (a.some.count != 10 or b.some.count != 21) return 1;
                let mut p: P = .{ .x = 1, .y = 2 };
                let mut q: P = .{ .x = 3, .y = 4 };
                match (.{ p, q }) {
                    .{ .{ .x = |&mut px| }, .{ .y = |&mut qy| } } => { px = 100; qy = 400; },
                }
                return if (p.x == 100 and q.y == 400) 0 else 2;
            };
        )") == 0);
    }

    SECTION("a temporary value can't be captured by `&mut`") {
        CHECK(helpers::raised(fmt::format("{}\n{}", SLOTS, R"(
            const make = fn(): O { return .none; };
            const f = fn(a: O): void {
                match (.{ make(), a }) {
                    .{ .some(|&mut x|), _ } => x.count = 1,
                    _ => {},
                }
            };
            pub const main = fn(): i32 { f(none); return 0; };
        )"),
                              sema::error::ILLEGAL_RVALUE_CAPTURE));
    }

    SECTION("listing one variable twice with a `&mut` capture warns") {
        const helpers::analysis_run warned{fmt::format("{}\n{}", SLOTS, R"(
            pub const main = fn(): i32 {
                let mut a: O = .{ .some = .{ .count = 2 } };
                match (.{ a, a }) {
                    .{ .some(|&mut x|), .some(|&y|) } => x.count += y.count,
                    _ => {},
                }
                let b: O = .{ .some = .{ .count = 3 } };
                match (.{ b, b }) {
                    .{ .some(|x|), .some(|y|) } => if (x.count != y.count) return 9,
                    _ => {},
                }
                return 0;
            };
        )")};
        CHECK(warned.codes().empty());
        REQUIRE(warned.warnings().size() == 1);
        CHECK(warned.warnings().front().contains("lists the same place twice"));
    }

    SECTION("places that overlap warn, and disjoint ones don't") {
        const auto                 warns{[](std::string_view setup, std::string_view values) {
            const helpers::analysis_run run_{fmt::format(R"(
                {}
                const S = struct {{ a: O, b: O }};
                pub const main = fn(): i32 {{
                    {}
                    match (.{{ {} }}) {{
                        .{{ .some(|&mut x|), .some(|&y|) }} => x.count += y.count,
                        _ => {{}},
                    }}
                    return 0;
                }};
            )",
                                                         SLOTS,
                                                         setup,
                                                         values)};
            INFO(fmt::format("{}", fmt::join(run_.messages(), "\n")));
            REQUIRE(run_.codes().empty());
            return !run_.warnings().empty();
        }};
        constexpr std::string_view fields{"let mut s: S = .{ .a = .none, .b = .none };"};
        constexpr std::string_view items{"let mut xs = [_]mut O{ .none, .none };"};
        CHECK(warns(fields, "s.a, s.a"));
        CHECK_FALSE(warns(fields, "s.a, s.b"));
        CHECK(warns("let mut p: O = .none; let r = &mut p;", "r, p"));
        CHECK(warns(items, "xs[0], xs[0]"));
        CHECK_FALSE(warns(items, "xs[0], xs[1]"));
        CHECK_FALSE(
            warns("let mut xs = [_]mut O{ .none, .none }; let i: usize = 0;", "xs[i], xs[1]"));
    }

    SECTION("a value that contains another overlaps it") {
        const helpers::analysis_run run_{fmt::format("{}\n{}", SLOTS, R"(
            const S = struct { a: O, b: O };
            pub const main = fn(): i32 {
                let mut s: S = .{ .a = .none, .b = .none };
                match (.{ s, s.a }) {
                    .{ .{ .a = .some(|&mut x|) }, .some(|&y|) } => x.count += y.count,
                    _ => {},
                }
                return 0;
            };
        )")};
        CHECK(run_.codes().empty());
        CHECK(run_.warnings().size() == 1);
    }
}

TEST_CASE("A match on several values works with every kind of value") {
    SECTION("in a generic function, per instantiation") {
        CHECK(helpers::compile_and_run(R"(
            const Opt = fn(comptime T: type): type { return union(enum) { none: void, some: T }; };
            const both = fn(comptime T: type, a: Opt(T), b: Opt(T)): T {
                return match (.{ a, b }) {
                    .{ .some(|x|), .some(|y|) } => x + y,
                    .{ .some(|x|), .none }, .{ .none, .some(|x|) } => x,
                    .{ .none, .none } => 0,
                };
            };
            pub const main = fn(): i32 {
                const a: Opt(i32) = .{ .some = 2 };
                const b: Opt(i32) = .{ .some = 3 };
                const n: Opt(u8) = .none;
                const s: Opt(u8) = .{ .some = 7 };
                if (both(i32, a, b) != 5 or both(u8, n, s) != 7) return 1;
                return if (both(u8, n, n) == 0) 0 else 2;
            };
        )") == 0);
    }

    SECTION("bit-packed fields, captured by value only") {
        constexpr std::string_view packed_struct{
            "const F = packed struct { pub a: u3, pub b: u5 };"};
        CHECK(helpers::compile_and_run(fmt::format("{}\n{}", packed_struct, R"(
            const f = fn(x: F, y: F): u8 {
                return match (.{ x, y }) {
                    .{ .{ .a = 1, .b = |b| }, .{ .a = |a| } } => @intCast(u8, b) + @intCast(u8, a),
                    _ => 0,
                };
            };
            pub const main = fn(): i32 {
                let x: F = .{ .a = 1, .b = 9 };
                let y: F = .{ .a = 4, .b = 0 };
                return if (f(x, y) == 13) 0 else 1;
            };
        )")) == 0);
        CHECK(helpers::raised(fmt::format("{}\n{}", packed_struct, R"(
            pub const main = fn(): i32 {
                let mut x: F = .{ .a = 1, .b = 2 };
                let mut y: F = x;
                match (.{ x, y }) {
                    .{ .{ .a = |&mut a| }, _ } => a = 2,
                    _ => {},
                }
                return 0;
            };
        )"),
                              sema::error::ILLEGAL_MATCH_PATTERN));
    }

    SECTION("a value reached through a reference, with a written `&`") {
        CHECK(run(R"(
            const f = fn(a: &O, b: O): i32 {
                return match (.{ a, b }) {
                    .{ &.some(|x|), .some(|y|) } => x.count + y.count,
                    _ => 0,
                };
            };
            pub const main = fn(): i32 { return f(&five, one) - 6; };
        )") == 0);
    }

    SECTION("a pointer is rejected, and a float needs a pattern for every other value") {
        CHECK(diags("const f = fn(p: ^O, b: O): i32 { return match (.{ p, b }) { _ => 1 }; };")
                  .message_contains("found '^O'"));
        CHECK(
            diags("const f = fn(x: f64, b: bool): i32 { return match (.{ x, b }) { .{ 1.0, true } "
                  "=> 1, .{ _, false } => 2 }; };")
                .message_contains("missing: .{ _, true }"));
    }
}

TEST_CASE("A match on several values runs at compile time") {
    SECTION("match comptime, with a guard and payload captures") {
        CHECK(run(R"(
            const pick = fn(comptime a: O, comptime b: O): i32 {
                return match comptime (.{ a, b }) {
                    .{ _, .none } => 1,
                    .{ .none, .some } => 2,
                    .{ .some(|x|), .some(|y|) } if y.count > x.count => 3,
                    .{ .some, .some } => 4,
                };
            };
            pub const main = fn(): i32 {
                return pick(one, none) * 1000 + pick(none, five) * 100 + pick(one, five) * 10 +
                       pick(five, one) - 1234;
            };
        )") == 0);
    }

    SECTION("a pair of types, compared by identity") {
        CHECK(run(R"(
            const Common = fn(comptime A: type, comptime B: type): type {
                return match comptime (.{ A, B }) {
                    .{ f64, _ }, .{ _, f64 } => f64,
                    .{ f32, _ }, .{ _, f32 } => f32,
                    _ => i64,
                };
            };
            pub const main = fn(): i32 {
                if (Common(f32, i8) != f32 or Common(i8, f64) != f64) return 1;
                return if (Common(u8, i8) == i64) 0 else 2;
            };
        )") == 0);
    }

    SECTION("enum literals and untyped numbers, ranges included") {
        CHECK(run(R"(
            pub const main = fn(): i32 {
                const a = match comptime (.{ .red, .blue }) {
                    .{ .red, .green } => 4,
                    .{ .red, .blue } => 2,
                    _ => 3,
                };
                const b = match comptime (.{ .red, 5 }) {
                    .{ .blue, _ } => 4,
                    .{ .red, 6 } => 5,
                    .{ _, 0..=5 } => 2,
                    _ => 3,
                };
                return if (a == 2 and b == 2) 0 else 1;
            };
        )") == 0);
    }

    SECTION("`&mut` captures write compile-time memory") {
        CHECK(run(R"(
            const both = fn(): i32 {
                comptime {
                    let mut p: O = .{ .some = .{ .count = 1 } };
                    let mut q: O = .{ .some = .{ .count = 2 } };
                    match (.{ p, q }) {
                        .{ .some(|&mut x|), .some(|&mut y|) } => { x.count += 10; y.count += 20; },
                        _ => {},
                    }
                    return p.some.count * 100 + q.some.count;
                }
            };
            pub const main = fn(): i32 { return both() - 1122; };
        )") == 0);
    }

    SECTION("a runtime match on known values folds") {
        CHECK(run(R"(
            pub const main = fn(): i32 {
                const folded = match (.{ one, five }) {
                    .{ .some(|x|), .some(|y|) } => x.count + y.count,
                    _ => 0,
                };
                return folded - 6;
            };
        )") == 0);
    }
}

TEST_CASE("A match on several values reports misuse") {
    using helpers::resolve_result;
    const auto check{[](std::string_view body, std::string_view message) {
        const auto found{diags(body)};
        INFO(fmt::format("{}", fmt::join(found.messages, "\n")));
        CHECK(found.message_contains(message));
    }};

    SECTION("a missing case is a tuple witness") {
        check("const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, .none } => 1, "
              ".{ .some, _ } => 2 }; };",
              "missing: .{ .none, .some }");
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ .x = a, .y = b }) { .{ .x = .none } "
            "=> 1, .{ .y = .none } => 2 }; };",
            "missing: .{ .y = .some }");
    }

    SECTION("patterns list one entry per value, as the values are listed") {
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, .none, _ } => 1, "
            "_ => 2 }; };",
            "This pattern has 3 entries, but the match has 2 values");
        check("const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .x = .none } => 1, _ "
              "=> 2 }; };",
              "takes its patterns by position");
        check("const f = fn(a: O, b: O): i32 { return match (.{ .x = a, .y = b }) { .{ .none, _ } "
              "=> 1, _ => 2 }; };",
              "names each pattern");
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ .x = a, .y = b }) { .{ .z = .none } "
            "=> 1, _ => 2 }; };",
            "lists no value named 'z'");
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, _ } => 1, .some "
            "=> 2, _ => 3 }; };",
            "takes one pattern for each");
    }

    SECTION("there is no single value to capture") {
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, _ } => |v| 1, _ "
            "=> 2 }; };",
            "has no single value to capture");
        check(
            "const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, _ } |v| => 1, _ "
            "=> 2 }; };",
            "has no single value to capture");
    }

    SECTION("an arm an earlier one covers") {
        check("const f = fn(a: O, b: O): i32 { return match (.{ a, b }) { .{ .none, _ } => 1, .{ "
              ".some, _ } => 2, .{ .none, .none } => 3 }; };",
              "can never match");
    }

    SECTION("the list of values itself") {
        check("const f = fn(a: O): i32 { return match (.{ a }) { .{ .none } => 1, _ => 2 }; };",
              "A match on one value takes it alone");
        check("const f = fn(a: O, b: O): i32 { return match (.{ .x = a, b }) { _ => 2 }; };",
              "all by position or all by name");
        check(
            "const f = fn(a: O, b: O, c: O): i32 { return match (.{ a, .{ b, c } }) { _ => 1 }; };",
            "An untyped `.{ ... }` has no type to match");
        check("const f = fn(comptime T: type, n: i32): i32 { return match (.{ T, n }) { _ => 1 }; "
              "};\npub const main = fn(): i32 { let n: i32 = 0; return f(i32, n) + match (.{ i32, "
              "n }) { _ => 1 }; };",
              "runs at compile time, but this value is only known at runtime");
    }

    SECTION("a list of values bound to a name suggests listing them in the match") {
        const helpers::analysis_run run_{fmt::format(
            "{}\nconst f = fn(a: O, b: O): i32 {{ let t = .{{ a, b }}; return 0; }};", SLOTS)};
        REQUIRE(!run_.out().diagnostics.empty());
        const auto& notes{run_.out().diagnostics[0].get_notes()};
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().text.contains("match (.{ a, b })"));
    }
}

} // namespace ghoti::tests
