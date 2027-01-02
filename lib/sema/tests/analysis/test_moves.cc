#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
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

TEST_CASE("An `errdefer` counts against a move only where the function may still fail") {
    // `{0}` is what follows the move, on the line after it
    constexpr std::string_view source{R"(
const E = enum {{ bad }};
const R = builtin.Result(i32, E);
const take = fn(v: i32): i32 {{ return v; }};
const may = fn(c: bool): R {{ if (c) return .err(.bad); return .ok(1); }};
const Checked = union(enum) {{ good: i32, poor: E }};
impl builtin.Unwrappable for Checked {{
    const Output = i32;
    const Residual = E;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, E) {{
        return match (self) {{
            .good(|&mut? v|) => .{{ .continue = v }},
            .poor(|e|) => .{{ .break = e }},
        }};
    }};
}}
impl builtin.Rewrappable for Checked {{
    const Residual = E;
    pub const from_residual = fn(e: E): Checked {{ return .{{ .poor = e }}; }};
}}
pub const f = fn(c: bool, x: i32): {0} {{
    errdefer _ = take(x);
    let n = may(c)?;
    let m = take(move x);
    {1}
}};
)"};

    SECTION("A return that can't fail never runs it") {
        const auto [type, exit]{GENERATE(table<std::string_view, std::string_view>({
            {"R", "return .ok(1);"},
            {"R", "return .ok(n + m);"},
            {"R", "return .{ .ok = n + m };"},
            {"R", "return n + m;"},
            {"R", "return 3;"},
            {"R", "if (n == m) return .ok(1); return .ok(2);"},
            {"Checked", "return .{ .good = n + m };"},
        }))};
        CAPTURE(type, exit);
        helpers::expect_accepted(fmt::format(fmt::runtime(source), type, exit));
    }

    SECTION("A return that does or may, and a later `?`, run it") {
        const auto [type, exit]{GENERATE(table<std::string_view, std::string_view>({
            {"R", "return .err(.bad);"},
            {"R", "return may(n == m);"},
            {"R", "let r = may(n == m); return r;"},
            {"R", "let k = may(n == m)?; return .ok(k);"},
            {"R", "if (n == m) return .err(.bad); return .ok(2);"},
            {"Checked", "return .{ .poor = .bad };"},
        }))};
        CAPTURE(type, exit);
        rejects(fmt::format(fmt::runtime(source), type, exit), error::MOVE_UNDER_DEFER, 23, 17);
    }
}

TEST_CASE("A compile-time call follows the same `errdefer` rule as a runtime one, on every path") {
    constexpr std::string_view source{R"(
const E = enum {{ bad }};
const R = builtin.Result(i32, E);
const take = fn(v: i32): i32 {{ return v; }};
const may = fn(c: bool): R {{ if (c) return .err(.bad); return .ok(1); }};
const f = fn(c: bool, x: i32): R {{
    errdefer _ = take(x);
    let n = may(c)?;
    let m = take(move x);
    {}
}};
const VALUE = f(false, 1);
pub const main = fn(): i32 {{ return match (VALUE) {{ .ok(|v|) => v, .err => 0 }}; }};
)"};
    const auto*                accepted{GENERATE("return .ok(m);",
                                                 "return m;",
                                                 "if (n == 2) return .ok(m); return .ok(n);",
                                                 "if (n == 2) return m; return .ok(n);")};
    helpers::expect_accepted(fmt::format(fmt::runtime(source), accepted));
    const auto* refused{GENERATE("return may(n == 2);",
                                 "let r = may(n == 2); return r;",
                                 "if (n == 2) return .err(.bad); return .ok(m);")};
    CAPTURE(accepted, refused);
    CHECK(helpers::raised(fmt::format(fmt::runtime(source), refused), error::MOVE_UNDER_DEFER));
}

TEST_CASE("Cancelling an `async fn` after a move runs an `errdefer`, so the move is an error") {
    constexpr std::string_view source{R"(
const R = builtin.Result(i32, i32);
const take = fn(v: i32): i32 {{ return v; }};
const wait = async fn(): i32 {{ return 1; }};
pub const f = async fn(x: i32): R {{
    errdefer _ = take(x);
    let first = wait().await;
    let m = take(move x);
    {}
    return .ok(first + m);
}};
pub const main = fn(): void {{ let g = f(1); _ = move g; }};
)"};
    helpers::expect_accepted(fmt::format(source, ""));
    rejects(fmt::format(source, "_ = wait().await;"), error::MOVE_UNDER_DEFER, 7, 17);
}

TEST_CASE("An `errdefer` that only hands a value on is skipped once the value has gone") {
    constexpr std::string_view source{R"(
@[move_only] const Owner = struct {{
    id: i32,
    pub const finish = fn(self): i32 {{ return self.id; }};
    pub const peek = fn(&self): i32 {{ return self.id; }};
}};
const E = enum {{ bad }};
const R = builtin.Result(i32, E);
const take = fn(o: Owner): i32 {{ return o.id; }};
const both = fn(a: Owner, b: Owner): i32 {{ return a.id + b.id; }};
const may = fn(c: bool): R {{ if (c) return .err(.bad); return .ok(1); }};
const f = fn(c: bool, o: Owner, p: Owner): R {{
    let mut log: i32 = 0;
    {}
    let n = may(c)?;
    {}
    let k = may(n == 2)?;
    return .ok(k + log + p.id);
}};
pub const main = fn(): i32 {{ return f(false, .{{ .id = 1 }}, .{{ .id = 2 }}).unwrap(); }};
)"};
    SECTION("it is one expression that takes only that value") {
        const auto* release{GENERATE("errdefer _ = take(move o);",
                                     "errdefer _ = o.finish();",
                                     "errdefer |_| _ = take(move o);")};
        const auto* moved{GENERATE("log += take(move o);",
                                   "log += o.finish();",
                                   "if (c) { log += take(move o); } else { log += o.finish(); }")};
        CAPTURE(release, moved);
        helpers::expect_accepted(fmt::format(fmt::runtime(source), release, moved));
    }
    SECTION("anything else still uses it") {
        const auto* release{GENERATE("errdefer { _ = take(move o); log += 1; }",
                                     "errdefer _ = o.peek();",
                                     "errdefer _ = both(move o, move p);",
                                     "defer _ = take(move o);")};
        CAPTURE(release);
        CHECK(helpers::raised(fmt::format(fmt::runtime(source), release, "log += take(move o);"),
                              error::MOVE_UNDER_DEFER));
    }
    SECTION("moved on some paths only") {
        CHECK(helpers::raised(fmt::format(fmt::runtime(source),
                                          "errdefer _ = take(move o);",
                                          "if (c) { log += take(move o); }"),
                              error::MOVE_UNDER_DEFER));
    }
}

TEST_CASE("A moved binding whose value has an error is still reported where it's used") {
    CHECK(helpers::raised("const a: i32 = blk: {"
                          "    let b = .{ 0 = 0 };"
                          "    _ = move b;"
                          "    for (0..1) |_| { break :blk b; }"
                          "    break :blk 1;"
                          "};",
                          error::READ_OF_UNDEFINED));
}

TEST_CASE("A copy of a move-only value is reported beside a match on several values") {
    CHECK(helpers::raised(
        "@[move_only] const Own = struct { n: i32 };"
        "pub const f = fn(items: []Own, k: i32): i32 {"
        "    let own = items[0];"
        "    return match (.{ k, items.len }) { .{ 0, _ } => own.n, .{ _, _ } => 0 };"
        "};",
        error::MOVE_ONLY_COPY));
}

TEST_CASE("An error dropped in an arm that never runs leaves the checks of the rest") {
    const auto skipped{GENERATE(as<std::string_view>{},
                                "if (false) { let y: u8 = @as(u8, 300); _ = y; }",
                                "let r: i32 = match (true) { true => n, false => @as(u8, 300), }; "
                                "_ = r;")};
    CAPTURE(skipped);
    const auto program{[&](std::string_view rest) {
        return fmt::format(R"(
        @[move_only] const M = struct {{ x: i32 }};
        const take = fn(m: M): void {{ _ = m; }};
        pub const f = fn(n: i32): i32 {{
            {}
            {}
        }};
    )",
                           skipped,
                           rest);
    }};
    helpers::expect_accepted(program("let x: M = .{ .x = 1 }; take(move x); return n;"));
    CHECK(helpers::raised(program("let x: M = .{ .x = 1 }; take(move x); take(move x); return n;"),
                          sema::error::READ_OF_UNDEFINED));
    CHECK(helpers::raised(program("if (n > 3) { return 1; }"), sema::error::RETURN_TYPE_MISMATCH));
}

} // namespace ghoti::tests
