#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/sema/error.hh"
#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"
#include "helpers/codegen.hh"
#include "helpers/formatter.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a `mut` capture in a destructuring is a copy its scope may write to") {
    CHECK(helpers::compile_and_run(R"(
const P = struct { x: i32, y: i32 };

pub const main = fn(): i32 {
    let t: struct { i32, i32 } = .{ 1, 2 };
    let .{ |mut a|, |b| } = t;
    a += b;
    if (a != 3 or t.0 != 1) return 1;

    let p = P{ .x = 4, .y = 5 };
    let .{ .|mut x|, .y = |mut y| } = p;
    x += 1;
    y += x;
    if (x != 5 or y != 10 or p.x != 4) return 2;

    comptime {
        let .{ |mut m|, |n| } = .{ 1, 2 };
        m += n;
        if (m != 3) @compileError("a `mut` capture folds at compile time");
    }
    return 0;
};
)") == 0);
}

TEST_CASE("a `mut` capture in a match arm copies what the arm matched") {
    CHECK(helpers::compile_and_run(R"(
const Opt = union(enum) { some: i32, none: void };
const P = struct { x: i32, y: i32 };

const bump = fn(t: struct { i32, i32 }): i32 {
    return match (t) {
        .{ |mut a|, |b| } if a == 1 => blk: {
            a += b;
            break :blk a;
        },
        .{ |mut a|, 7 }, .{ 7, |mut a| } => blk: {
            a *= 2;
            break :blk a;
        },
        _ => 0,
    };
};

pub const main = fn(): i32 {
    let t: struct { i32, i32 } = .{ 1, 2 };
    if (bump(t) != 3 or t.0 != 1) return 1;
    if (bump(.{ 5, 7 }) != 10 or bump(.{ 7, 6 }) != 12) return 2;

    let o: Opt = .{ .some = 4 };
    match (o) {
        .some(|mut v|) => {
            v += 1;
            if (v != 5) return 3;
        },
        .none => return 4,
    }

    let n: i32 = 5;
    let doubled = match (n) {
        5 => |mut v| blk: {
            v *= 2;
            break :blk v;
        },
        _ => 0,
    };
    if (doubled != 10 or n != 5) return 5;

    let p = P{ .x = 1, .y = 2 };
    match (p) {
        .{ .|mut x|, .y = 2 } => {
            x += 1;
            if (x != 2 or p.x != 1) return 6;
        },
        _ => return 7,
    }

    let folded = match comptime (5) {
        5 => |mut v| blk: {
            v += 1;
            break :blk v;
        },
        _ => 0,
    };
    return folded - 6;
};
)") == 0);
}

TEST_CASE("a `mut` capture of an `if`, `while` or `for` is a copy per body") {
    CHECK(helpers::compile_and_run(R"(
const Opt = builtin.Option(i32);

pub const main = fn(): i32 {
    let o = Opt{ .some = 1 };
    if (o) |mut v| {
        v += 1;
        if (v != 2) return 1;
    }

    let mut left = Opt{ .some = 3 };
    let mut total: i32 = 0;
    while (left) |mut v| {
        v *= 2;
        total += v;
        left = Opt{ .none = {} };
    }
    if (total != 6) return 2;

    let xs = [3]i32{ 1, 2, 3 };
    for (xs, 0uz..) |mut x, i| {
        x += @intCast(i32, i);
        total += x;
    }
    if (total != 15 or xs[0] != 1) return 3;

    for (0..3) |mut i| {
        i += 10;
        total += @intCast(i32, i);
    }
    return total - 48;
};
)") == 0);
}

TEST_CASE("a `mut` capture is a copy, so it takes no view, no discard and no `const`") {
    const std::string copy{"A `mut` capture is a copy; to write through to the value itself, "
                           "capture it as `|&mut v|`"};
    helpers::test_parser_fail("if (a) |mut &v| {};",
                              syntax::diagnostic{copy, syntax::error::ILLEGAL_CAPTURE, 0, 12});
    helpers::test_parser_fail("for (a) |mut ^x| {};",
                              syntax::diagnostic{copy, syntax::error::ILLEGAL_CAPTURE, 0, 13});
    helpers::test_parser_fail("if (a) |mut _| {};",
                              syntax::diagnostic{"A discarded capture `_` can't take a modifier",
                                                 syntax::error::ILLEGAL_CAPTURE,
                                                 0,
                                                 12});
    helpers::test_parser_fail("const .{ |mut a|, |b| } = .{ 1, 2 };",
                              syntax::diagnostic{"A `const` destructuring binds constants, so its "
                                                 "captures can't be `mut`",
                                                 syntax::error::ILLEGAL_CAPTURE,
                                                 0,
                                                 6});
}

TEST_CASE("a name is a `mut` capture in every alternative that binds it, or in none") {
    const auto found{helpers::analysis_diagnostics(R"(
pub const main = fn(): i32 {
    let t: struct { i32, i32 } = .{ 1, 2 };
    return match (t) {
        .{ |mut a|, 1 }, .{ |a|, _ } => a,
    };
};
)")};
    const auto at{std::ranges::find_if(found.errors, [](const sema::diagnostic& d) {
        return d.get_error() == sema::error::ILLEGAL_MATCH_PATTERN;
    })};
    REQUIRE(at != found.errors.end());
    CHECK(at->get_message() == "Name 'a' is a `mut` capture in one alternative and not in another");
}

TEST_CASE("formatter round-trips `mut` captures") {
    const auto src{GENERATE(as<std::string_view>{},
                            R"(let .{ |mut a|, .|mut x|, .y = |mut y| } = t;
)",
                            R"(if (res) |mut v| {
    ok(v);
} else |mut e| {
    log(e);
}
)",
                            R"(while (it.next()) |mut item| {
    use(item);
}
)",
                            R"(for (xs, 0..) |mut x, i| {
    use(x, i);
}
)",
                            R"(const n = match (o) {
    .some(|mut v|) => v,
    _ => |mut w| w,
};
)")};
    helpers::round_trips(src);
}

} // namespace ghoti::tests
