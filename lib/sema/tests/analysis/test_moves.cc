#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

auto rejects(std::string_view source, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(source, sema::diagnostic{code, std::pair{line, column}});
}

} // namespace

TEST_CASE("A moved binding can't be used until it is assigned again") {
    rejects(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let x: i32 = 1;
    take(move x);
    take(x);
};
)",
            error::READ_OF_UNDEFINED,
            5,
            8);

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): i32 {
    let mut x: i32 = 1;
    take(move x);
    x = 2;
    return x;
};
)");
}

TEST_CASE("A borrow, a field or a second move of a moved binding is a use of it") {
    rejects(R"(
const take = fn(v: i32): void { _ = v; };
const peek = fn(v: &i32): void { _ = v; };
pub const f = fn(): void {
    let x: i32 = 1;
    take(move x);
    peek(&x);
};
)",
            error::READ_OF_UNDEFINED,
            6,
            9);

    rejects(R"(
const P = struct { a: i32 };
pub const f = fn(): void {
    let mut p: P = .{ .a = 1 };
    let q = move p;
    p.a = 2;
    _ = q;
};
)",
            error::READ_OF_UNDEFINED,
            5,
            5);

    rejects(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(v: i32): void {
    take(move v);
    take(move v);
};
)",
            error::READ_OF_UNDEFINED,
            4,
            9);

    rejects(R"(
const Conn = struct {
    fd: i32,

    pub const close = fn(&mut self): void { self.fd = -1; };
};
const hand_off = fn(c: Conn): void { _ = c; };
pub const f = fn(): void {
    let mut conn: Conn = .{ .fd = 3 };
    hand_off(move conn);
    conn.close();
};
)",
            error::READ_OF_UNDEFINED,
            10,
            14);
}

TEST_CASE("A move on some paths, or in a loop, leaves the binding maybe moved") {
    rejects(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(c: bool): void {
    let x: i32 = 1;
    if (c) { take(move x); }
    take(x);
};
)",
            error::READ_OF_UNDEFINED,
            5,
            8);

    rejects(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(n: usize): void {
    let x: i32 = 1;
    for (0..n) |_| { take(move x); }
};
)",
            error::READ_OF_UNDEFINED,
            4,
            26);

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(n: usize): void {
    let mut x: i32 = 1;
    for (0..n) |i| {
        take(move x);
        x = @intCast(i32, i);
    }
};
)");

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(c: bool): void {
    let x: i32 = 1;
    if (c) {
        take(move x);
        return;
    }
    take(x);
};
)");
}

TEST_CASE("A binding a loop's body declares is a new one each time around") {
    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(items: []i32): void {
    for (items) |item| { take(move item); }
    let mut i: i32 = 0;
    while (i < 3) : (i += 1) {
        let next = i * 2;
        let mut again: i32 = undefined;
        again = next;
        take(move next);
        take(move again);
    }
};
)");
}

TEST_CASE("A move that a pending `defer` would use is an error at the move") {
    const auto diagnostics{helpers::analysis_diagnostics(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let x: i32 = 1;
    defer take(x);
    take(move x);
};
)")};
    REQUIRE(diagnostics.errors.size() == 1);
    const auto& found{*diagnostics.errors.begin()};
    CHECK(found.get_error() == error::MOVE_UNDER_DEFER);
    REQUIRE(found.get_notes().size() == 1);
    REQUIRE(found.get_notes().front().at);
    CHECK(found.get_notes().front().at->span.start.line == 4);

    rejects(R"(
const peek = fn(v: &i32): void { _ = v; };
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let x: i32 = 1;
    defer peek(&x);
    take(move x);
};
)",
            error::MOVE_UNDER_DEFER,
            6,
            9);

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let mut x: i32 = 1;
    take(move x);
    x = 2;
    defer take(x);
};
)");

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let mut x: i32 = 1;
    defer take(x);
    take(move x);
    x = 2;
};
)");
}

TEST_CASE("`move` takes a whole local or parameter of the function it is in") {
    rejects(R"(
const make = fn(): i32 { return 1; };
pub const f = fn(): i32 { return move make(); };
)",
            error::ILLEGAL_MOVE,
            2,
            33);

    rejects(R"(
let mut global: i32 = 1;
pub const f = fn(): i32 { return move global; };
)",
            error::ILLEGAL_MOVE,
            2,
            33);

    rejects(R"(
pub const f = fn(): i32 {
    let x: i32 = 1;
    let get = fn(): i32 { return move x; };
    return get();
};
)",
            error::ILLEGAL_MOVE,
            3,
            33);
}

TEST_CASE("`move` is still a name where no name follows it") {
    helpers::expect_accepted(R"(
const move = fn(v: i32): i32 { return v; };
pub const f = fn(x: i32): i32 {
    let moved = move(move x);
    return moved;
};
)");
}

TEST_CASE("Code that only runs at compile time is checked the same way") {
    rejects(R"(
const VALUE = blk: {
    let a: i32 = 1;
    let b = move a;
    break :blk a + b;
};
pub const main = fn(): i32 { return VALUE; };
)",
            error::READ_OF_UNDEFINED,
            4,
            15);

    rejects(R"(
const VALUE = blk: {
    let mut u: i32 = undefined;
    break :blk u;
};
pub const main = fn(): i32 { return VALUE; };
)",
            error::READ_OF_UNDEFINED,
            3,
            15);

    rejects(R"(
const Make = fn(comptime n: usize): type {
    let x: usize = n;
    let y = move x;
    return [x + y]u8;
};
pub const main = fn(): i32 {
    let made: Make(2) = @splat(0);
    return made[0];
};
)",
            error::READ_OF_UNDEFINED,
            4,
            12);

    rejects(R"(
const pick = fn(comptime T: type): T {
    let v: T = 3;
    let w = move v;
    return v + w;
};
pub const main = fn(): i32 { return comptime pick(i32); };
)",
            error::READ_OF_UNDEFINED,
            4,
            11);

    helpers::expect_accepted(R"(
const pick = fn(comptime T: type, c: bool): T {
    let mut v: T = undefined;
    if (c) { v = 3; } else { @compileError("no value"); }
    let w = move v;
    v = 4;
    return v + w;
};
const VALUE = pick(i32, true);
pub const main = fn(): i32 { return VALUE; };
)");
}

TEST_CASE("What a capture binds is new each time, whatever became of the last one") {
    constexpr std::string_view source{R"(@[move_only] const H = struct {{ id: i32 }};
const take = fn(h: H): i32 {{ return h.id; }};
const make = fn(n: i32): builtin.Result(H, i32) {{ return .ok(.{{ .id = n }}); }};
pub const f = fn(): i32 {{
    let mut sum: i32 = 0;
    for (0i32..3) |i| {{ {} }}
    return sum;
}};
)"};
    helpers::expect_accepted(
        fmt::format(source, "match (make(i)) { .ok(|h|) => sum += take(move h), .err => {}, }"));
    helpers::expect_accepted(fmt::format(source, "if (make(i)) |h| { sum += take(move h); }"));
    helpers::expect_accepted(
        fmt::format(source, "if (make(i)) |mut h| { h.id += 1; sum += take(move h); }"));
    helpers::expect_accepted(fmt::format(
        source,
        "match (make(i)) { .ok(|mut h|) => { h.id += 1; sum += take(move h); }, .err => {}, }"));

    // Within one turn it is still handed on only once
    CHECK(helpers::raised(
        fmt::format(source,
                    "match (make(i)) { .ok(|h|) => sum += take(move h) + take(move h), "
                    ".err => {}, }"),
        sema::error::READ_OF_UNDEFINED));
}

} // namespace ghoti::tests
