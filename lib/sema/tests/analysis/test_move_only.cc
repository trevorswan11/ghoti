#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(@[move_only] const Conn = struct {
    fd: i32,

    pub const close = fn(&mut self): void { self.fd = -1; };
    pub const peek = fn(&self): i32 { return self.fd; };
    pub const into_fd = fn(self): i32 { return self.fd; };
};
const Pair = struct { a: Conn, n: i32 };
const open = fn(fd: i32): Conn { return .{ .fd = fd }; };
const take = fn(c: Conn): i32 { return c.fd; };
const look = fn(c: &Conn): i32 { return c.fd; };
)"};

// The prelude's lines come first, so a body's first line is line 11
constexpr usize BODY{11};

auto accepts(std::string_view body) -> void {
    helpers::expect_accepted(fmt::format("{}{}", PRELUDE, body));
}

auto rejects(std::string_view body, usize line, usize column) -> void {
    helpers::expect_diagnostics(
        fmt::format("{}{}", PRELUDE, body),
        sema::diagnostic{error::MOVE_ONLY_COPY, std::pair{BODY + line, column}});
}

[[nodiscard]] auto message_of(std::string_view body) -> std::string {
    const auto found{helpers::analysis_diagnostics(fmt::format("{}{}", PRELUDE, body))};
    REQUIRE(found.errors.size() == 1);
    return found.errors.begin()->get_message().value_or(std::string{});
}

} // namespace

TEST_CASE("A by-value use of a move-only binding needs `move`") {
    rejects("pub const f = fn(c: Conn): i32 {\n    let n = take(c);\n    return n;\n};\n", 1, 16);
    rejects(
        "pub const f = fn(c: Conn): i32 {\n    let d = c;\n    return take(move d);\n};\n", 1, 4);
    rejects("pub const f = fn(): i32 {\n    let mut c = open(1);\n    let d = c;\n"
            "    return take(move d) + look(&c);\n};\n",
            2,
            12);
    rejects("pub const f = fn(c: Conn): i32 {\n    let p: Pair = .{ .a = c, .n = 1 };\n"
            "    return p.n;\n};\n",
            1,
            19);
    rejects("pub const f = fn(c: Conn): i32 {\n    let mut d = open(2);\n    d = c;\n"
            "    return take(move d);\n};\n",
            2,
            4);
    accepts(R"(pub const f = fn(c: Conn): i32 {
    let d = move c;
    let mut e = open(2);
    e = move d;
    let p: Pair = .{ .a = move e, .n = 1 };
    return take(open(3)) + look(&p.a) + p.n + open(4).into_fd();
};
)");
}

TEST_CASE("A reference, a copyable field and a `&self` method copy nothing") {
    accepts(R"(pub const f = fn(c: Conn): i32 {
    let mut d = move c;
    let n = d.fd + look(&d) + d.peek();
    d.close();
    return n + take(move d);
};
)");
}

TEST_CASE("A type that holds a move-only value is move-only, and the error says where") {
    CHECK(message_of("pub const f = fn(p: Pair): i32 { let q = p; return q.n; };\n")
              .contains("since it holds a 'Conn' in `.a`"));
    CHECK(message_of("pub const f = fn(cs: [2]Conn): void { let ds = cs; _ = ds; };\n")
              .contains("in `[..]`"));
    CHECK(message_of("const Opt = union(enum) { some: Pair, none: void };\n"
                     "pub const f = fn(o: Opt): void { let p = o; _ = p; };\n")
              .contains("in `.some.a`"));
    CHECK(message_of("pub const f = fn(t: struct { i32, Conn }): void { let u = t; _ = u; };\n")
              .contains("in `.1`"));
}

TEST_CASE("`@[move_only]` marks a union, an enum, and what a type constructor returns") {
    constexpr std::string_view source{R"(@[move_only] const Mode = enum { read, write };
@[move_only] const Either = union(enum) { l: i32, r: i32 };
@[move_only] const Box = fn(comptime T: type): type {
    return struct {
        v: T,

        pub const get = fn(&self): T { return self.v; };
    };
};
)"};

    const auto codes{[&](std::string_view body) {
        std::vector<error> found;
        const auto         all{helpers::analysis_diagnostics(fmt::format("{}{}", source, body))};
        for (const auto& d : all.errors) { found.emplace_back(d.get_error()); }
        return found;
    }};
    CHECK(codes("pub const f = fn(m: Mode): void { let n = m; _ = n; };\n") ==
          std::vector{error::MOVE_ONLY_COPY});
    CHECK(codes("pub const f = fn(e: Either): void { let n = e; _ = n; };\n") ==
          std::vector{error::MOVE_ONLY_COPY});
    CHECK(codes("pub const f = fn(b: Box(i32)): i32 { let c = b; return c.v; };\n") ==
          std::vector{error::MOVE_ONLY_COPY});
    CHECK(
        codes("pub const f = fn(b: Box(i32)): i32 { let c = move b; return c.get(); };\n").empty());
    CHECK(codes("@[move_only] const n: i32 = 1;\n") == std::vector{error::ILLEGAL_ATTRIBUTE});
}

TEST_CASE("Reading a move-only field or element by value copies it out of its binding") {
    rejects(
        "pub const f = fn(p: &mut Pair): i32 {\n    let c = p.a;\n    return take(move c);\n};\n",
        1,
        13);
    rejects(
        "pub const f = fn(cs: [2]Conn): i32 {\n    let c = cs[0];\n    return take(move c);\n};\n",
        1,
        14);
    rejects("pub const f = fn(): i32 {\n    let mut p: Pair = .{ .a = open(1), .n = 2 };\n"
            "    let c = p.a;\n    return take(move c) + p.n;\n};\n",
            2,
            13);
}

TEST_CASE("`@field` read by value copies a move-only field, and borrowed or assigned it doesn't") {
    rejects("const first = fn(p: &Pair, comptime name: []u8): i32 {\n"
            "    let c = @field(p, name);\n    return take(move c);\n};\n"
            "pub const f = fn(p: &Pair): i32 { return first(p, \"a\"); };\n",
            1,
            18);
    accepts(R"(const peek = fn(p: &Pair, comptime name: []u8): i32 {
    return look(&@field(p, name));
};
const swap_in = fn(p: &mut Pair, comptime name: []u8): void {
    @field(p, name) = open(9);
};
pub const f = fn(p: &mut Pair): i32 {
    swap_in(p, "a");
    return peek(p, "a") + @field(p, "n");
};
)");
}

TEST_CASE("`@field` of a move-only local copies nothing where the field is borrowed or assigned") {
    accepts(R"(const all = fn(p: Pair): i32 {
    let mut q = move p;
    let mut sum: i32 = 0;
    unroll for (@typeInfo(Pair).struct.fields) |field| {
        if comptime (field.type == Conn) {
            sum += look(&@field(q, field.name));
            @field(q, field.name) = open(sum);
            let slot = &mut @field(q, field.name);
            sum += look(slot);
        }
    }
    return sum + look(&q.a);
};
pub const f = fn(p: Pair): i32 { return all(move p); };
)");
    rejects("const first = fn(p: Pair, comptime name: []u8): i32 {\n"
            "    let c = @field(p, name);\n    return take(move c);\n};\n"
            "pub const f = fn(p: Pair): i32 { return first(move p, \"a\"); };\n",
            1,
            18);
}

TEST_CASE("`return x` and `break :label x` hand a move-only binding on without `move`") {
    accepts(R"(pub const wrapped = fn(c: Conn): Pair { return .{ .a = c, .n = 1 }; };
pub const called = fn(c: Conn): i32 { return take(c); };
pub const guarded = fn(c: Conn): builtin.Result(Conn, i32) {
    errdefer _ = look(&c);
    return .ok(c);
};
pub const f = fn(c: bool, a: Conn, b: Conn): Conn {
    if (c) { return a; }
    let out = blk: { break :blk b; };
    return out;
};
pub const g = fn(): Conn {
    let mut c = open(1);
    c.close();
    return c;
};
pub const h = fn(p: Pair): Conn { return p.a; };
)");

    helpers::expect_diagnostics(
        fmt::format("{}{}",
                    PRELUDE,
                    "pub const f = fn(c: Conn): Conn {\n    defer _ = look(&c);\n    return "
                    "c;\n};\n"),
        sema::diagnostic{error::MOVE_UNDER_DEFER, std::pair{BODY + 2, 4UZ}});

    helpers::expect_diagnostics(
        fmt::format("{}{}",
                    PRELUDE,
                    "pub const f = fn(c: Conn): i32 {\n    let d = blk: { break :blk c; };\n"
                    "    return take(move d) + look(&c);\n};\n"),
        sema::diagnostic{error::READ_OF_UNDEFINED, std::pair{BODY + 2, 31UZ}});
}

TEST_CASE("A `return` hands a binding on once, so building the value from it twice copies it") {
    rejects("pub const f = fn(c: Conn): [2]Conn { return .{ c, c }; };\n", 0, 45);
    accepts("pub const f = fn(a: Conn, b: Conn): [2]Conn { return .{ a, b }; };\n");
}

TEST_CASE("A generic is checked at each instance, and names the call that made it") {
    const auto found{helpers::analysis_diagnostics(fmt::format(
        "{}{}",
        PRELUDE,
        "const dup = fn(v: auto): @TypeOf(v) {\n    let copy = v;\n    return copy;\n};\n"
        "pub const f = fn(c: Conn): i32 { return dup(1) + take(dup(move c)); };\n"))};
    REQUIRE(found.errors.size() == 1);
    const auto& d{*found.errors.begin()};
    CHECK(d.get_error() == error::MOVE_ONLY_COPY);
    REQUIRE_FALSE(d.get_notes().empty());
    REQUIRE(d.get_notes().front().at);
    CHECK(d.get_notes().front().at->span.start.line == BODY + 4);
}

TEST_CASE("A pack of move-only values is moved whole, and an unrolled copy moves its own") {
    accepts(R"(const sum = fn(cs...): i32 {
    let mut total: i32 = 0;
    unroll for (cs) |c| { total += take(move c); }
    return total;
};
pub const f = fn(rest...): i32 { return sum(move rest...); };
pub const g = fn(): i32 { return f(open(1), open(2)); };
)");
}

TEST_CASE("A `move x` capture takes the binding, and a plain capture of a move-only one copies") {
    accepts(R"(pub const f = fn(): i32 {
    let c = open(4);
    let mut n: i32 = 3;
    let get = fn(): i32 |move c, move n| { return look(&c) + n; };
    n = 10;
    let d = open(20);
    let shared = fn(): i32 |&d| { return look(d); };
    return get() + n + shared() + take(move d);
};
)");

    helpers::expect_diagnostics(
        fmt::format("{}{}",
                    PRELUDE,
                    "pub const f = fn(): i32 {\n    let c = open(4);\n"
                    "    let get = fn(): i32 |move c| { return look(&c); };\n"
                    "    return get() + look(&c);\n};\n"),
        sema::diagnostic{error::READ_OF_UNDEFINED, std::pair{BODY + 3, 24UZ}});

    rejects("pub const f = fn(): i32 {\n    let c = open(4);\n"
            "    let get = fn(): i32 { return look(&c); };\n    return get();\n};\n",
            2,
            14);
    rejects("pub const f = fn(): i32 {\n    let c = open(4);\n"
            "    let get = fn(): i32 |c| { return look(&c); };\n    return get();\n};\n",
            2,
            14);
}

TEST_CASE("A closure that took a move-only value is move-only itself, and a call doesn't copy it") {
    rejects("pub const f = fn(): i32 {\n    let c = open(4);\n"
            "    let get = fn(): i32 |move c| { return look(&c); };\n    let again = get;\n"
            "    return get() + again();\n};\n",
            3,
            4);
    accepts(R"(const run = fn(g: impl Fn(): i32): i32 { return g(); };
pub const f = fn(): i32 {
    let c = open(4);
    let get = fn(): i32 |move c| { return look(&c); };
    let first = get();
    let mut handed = move get;
    return first + handed() + run(move handed);
};
)");
}

TEST_CASE("A closure can't give away a move-only value it captured, however it is used") {
    const auto [closure, column]{GENERATE(table<std::string_view, usize>({
        {"fn(): Conn |move c| { return c; }", 34},
        {"fn(): Conn |move mut c| { c.fd += 1; return c; }", 49},
        {"fn(): i32 |move c| { return take(c); }", 44},
        {"fn(): i32 |move mut c| { return take(c); }", 48},
        {"fn(): i32 |move c| { let d = c; return d.fd; }", 33},
        {"fn(): Pair |move c| { return .{ .a = c, .n = 1 }; }", 42},
        {"fn(): Conn |move c| { return if (true) c else c; }", 51},
        {"fn(): i32 |move c| { return c.into_fd(); }", 49},
        {"fn(): i32 |move c| { let h = fn(): i32 |move c| { return c.fd; }; return h(); }", 41},
        {"fn(): i32 |move c| { let h = fn(): i32 { return c.fd; }; return h(); }", 41},
        {"fn(): Conn |move p| { return p.a; }", 42},
        {"fn(): i32 |move p| { let q = p.a; return q.fd; }", 42},
        {"fn(): i32 |move p| { return p.a.into_fd(); }", 51},
        {"fn(): Conn |&c| { return c; }", 30},
        {"fn(): i32 |&c| { return look(c) + take(c); }", 50},
    }))};
    CAPTURE(closure);
    rejects(
        fmt::format("pub const f = fn(c: Conn, p: Pair): void {{\n    let g = {};\n    _ = g();\n"
                    "}};\n",
                    closure),
        1,
        column);
}

TEST_CASE("Moving a capture out of its closure is refused by name, and one not taken is told how") {
    constexpr auto body{
        "pub const f = fn(c: Conn): i32 {{\n    let g = fn(): i32 {}{{ return take(move c); "
        "}};\n    return g();\n}};\n"};
    const auto taken{message_of(fmt::format(body, "|move c| "))};
    CHECK(taken.contains("called again"));
    CHECK_FALSE(taken.contains("capture it with"));
    CHECK(message_of(fmt::format(body, "|&c| ")).contains("capture it with `move`"));
}

TEST_CASE("A closure lends what it captured, copies what it can, and takes from an `Option`") {
    accepts(R"(const touch = fn(c: &mut Conn): void { c.fd += 1; };
const same = fn(a: &Pair, n: i32): bool { return a.n == n; };
pub const f = fn(c: Conn, p: Pair): i32 {
    let mut n: i32 = 1;
    let g = fn(): i32 |move mut c, move p, move n| {
        touch(&mut c);
        c.close();
        let inner = fn(): i32 |&c| { return c.peek(); };
        let kept = n;
        if (same(p, kept)) { return look(c) + inner(); }
        return p.a.peek() + p.a.fd + kept;
    };
    n = 2;
    return g() + g() + n;
};
)");
}

TEST_CASE("A closure lends what it captured by reference, and reads a captured tag") {
    accepts(R"(@[move_only] const Kind = union(enum) { conn: Conn, none: void };
pub const f = fn(k: Kind): i32 {
    let mut c: Conn = .{ .fd = 1 };
    let g = fn(): i32 |&mut c| { c.fd += 1; return look(c); };
    let mut held: Kind = .none;
    held = .{ .conn = .{ .fd = 2 } };
    let named = fn(): usize |move k, &mut held| { return @tagName(k).len + @tagName(held).len; };
    return g() + @as(i32, @intCast(named()));
};
)");
    rejects("pub const f = fn(): i32 {\n    let mut c: Conn = .{ .fd = 1 };\n    c.fd = 2;\n"
            "    let g = fn(): i32 |&mut c| { return look(c) + take(c); };\n    return g();\n};\n",
            3,
            55);
}

TEST_CASE("A copied capture of a move-only binding offers `move x` and `&x`") {
    const auto found{helpers::analysis_diagnostics(
        fmt::format("{}{}",
                    PRELUDE,
                    "pub const f = fn(): i32 {\n    let c = open(4);\n"
                    "    let get = fn(): i32 |c| { return look(&c); };\n    return get();\n};\n"))};
    REQUIRE(found.errors.size() == 1);
    const auto fixes{found.errors[0].get_fixes()};
    REQUIRE(fixes.size() == 2);
    REQUIRE(fixes[0].edits.size() == 1);
    CHECK(fixes[0].edits[0].replacement == "move c");
    CHECK(fixes[1].edits[0].replacement == "&c");
}

TEST_CASE("A copy into a `let mut` is checked in a generic's instance too") {
    rejects("const keep = fn(c: auto): i32 {\n    let mut r = c;\n    r.fd += 1;\n"
            "    return r.fd;\n};\npub const f = fn(): i32 { return keep(open(1)); };\n",
            1,
            4);
}

TEST_CASE("A generator or a future is move-only, so handing one on takes `move`") {
    constexpr std::string_view source{R"(const count = gen fn(n: i32): i32 {
    let mut i: i32 = 0;
    while (i < n) : (i += 1) { yield i; }
};
const drain = fn(items: impl builtin.Iterator): i32 {
    let mut rest = move items;
    let mut total: i32 = 0;
    while (rest.next()) |x| { total += x; }
    return total;
};
)"};

    helpers::expect_accepted(fmt::format("{}{}",
                                         source,
                                         "pub const f = fn(): i32 {\n    let g = count(3);\n"
                                         "    return drain(move g) + drain(count(2));\n};\n"));
    helpers::expect_diagnostics(fmt::format("{}{}",
                                            source,
                                            "pub const f = fn(): i32 {\n    let g = count(3);\n"
                                            "    let n = drain(g);\n    return n;\n};\n"),
                                sema::diagnostic{error::MOVE_ONLY_COPY, std::pair{12UZ, 17UZ}});
}

TEST_CASE("A copy inside another module's generics is one error, at the call outside them all") {
    constexpr std::string_view lib_gh{R"(const keep = fn(v: auto): i32 {
    let held = v;
    _ = &held;
    return 1;
};
pub const show = fn(v: auto): i32 { return keep(move v); };
)"};
    const std::vector          imports{helpers::mock_file{.path = "lib.gh", .source = lib_gh}};
    const auto                 errors_of{[&](std::string_view argument) {
        return helpers::analysis_diagnostics(
                   fmt::format("import \"lib.gh\" as lib;\n@[move_only] const Conn = struct {{ fd: "
                               "i32 }};\npub const f = fn(c: Conn): i32 {{\n    return "
                               "lib.show({});\n}};\n",
                               argument),
                   imports)
            .errors;
    }};

    // Passed by value, the call is told to `move` it, and the library's own copy adds nothing
    const auto by_value{errors_of("c")};
    REQUIRE(by_value.size() == 1);
    CHECK(by_value.begin()->get_error() == error::MOVE_ONLY_COPY);
    CHECK(UNWRAP(by_value.begin()->get_span()).start == source_location{3, 19});

    // Moved in, the copy the library makes is the caller's to fix, with the copy in a note
    const auto moved{errors_of("move c")};
    REQUIRE(moved.size() == 1);
    CHECK(moved.begin()->get_error() == error::MOVE_ONLY_COPY);
    CHECK(UNWRAP(moved.begin()->get_span()).start == source_location{3, 19});
    REQUIRE_FALSE(moved.begin()->get_notes().empty());
    REQUIRE(moved.begin()->get_notes().front().at);
    CHECK(moved.begin()->get_notes().front().at->span.start.line == 1);
}

TEST_CASE("A by-value `for` over a move-only array copies it, whatever kind of binding it is") {
    rejects("pub const f = fn(cs: [2]Conn): i32 {\n    let mut t: i32 = 0;\n"
            "    for (cs) |c| { t += take(move c); }\n    return t;\n};\n",
            2,
            14);
    accepts(R"(pub const f = fn(cs: [2]Conn): i32 {
    let mut t: i32 = 0;
    for (cs) |&c| { t += look(c); }
    for (move cs) |c| { t += take(move c); }
    return t;
};
)");
}

TEST_CASE("A `for` that borrows the items of `*p` walks them where they are") {
    accepts(R"(pub const f = fn(p: &[2]Conn, q: &mut [2]Conn): i32 {
    let mut t: i32 = 0;
    for (*p) |&c| { t += look(c); }
    for (*q) |&mut c| { c.close(); }
    return t;
};
)");
    rejects("pub const f = fn(p: &[2]Conn): i32 {\n    let mut t: i32 = 0;\n"
            "    for (*p) |c| { t += take(move c); }\n    return t;\n};\n",
            2,
            9);
}

TEST_CASE("A by-value `for` over a slice of move-only values copies each one out of it") {
    rejects("pub const f = fn(cs: []Conn): i32 {\n    let mut t: i32 = 0;\n"
            "    for (cs) |c| { t += take(move c); }\n    return t;\n};\n",
            2,
            14);
    rejects("pub const f = fn(ps: []Pair): i32 {\n    let mut t: i32 = 0;\n"
            "    for (ps, 0..) |p, i| { t += p.n + @intCast(i32, i); }\n    return t;\n};\n",
            2,
            19);
    accepts(R"(pub const f = fn(cs: []Conn, ns: []i32): i32 {
    let mut t: i32 = 0;
    for (cs) |&c| { t += look(c); }
    for (cs, ns) |&c, n| { t += look(c) + n; }
    return t;
};
)");
}

TEST_CASE("`*p` read by value copies a move-only value, and a comparison or a borrow doesn't") {
    rejects(
        "pub const f = fn(p: ^mut Conn): i32 {\n    let c = *p;\n    return take(move c);\n};\n",
        1,
        12);
    rejects("pub const f = fn(p: &mut Conn): Conn { return *p; };\n", 0, 46);
    accepts(R"(const same = fn(a: &Pair, b: &Pair): bool { return a.n == b.n; };
pub const f = fn(p: ^mut Conn, c: Conn, d: Conn): i32 {
    *p = move c;
    let pair: Pair = .{ .a = move d, .n = 1 };
    return look(pair.a) + @intFromBool(i32, same(pair, pair));
};
)");
}

TEST_CASE(
    "An element lent to a `&T` parameter isn't copied, whatever the later arguments work out") {
    accepts(R"(const both = fn(a: &Conn, b: &Conn, n: i32): i32 { return a.fd + b.fd + n; };
pub const f = fn(cs: []Conn, i: usize, n: i32): i32 {
    return both(cs[i], cs[i - 1], (n + 1) * 2 - n);
};
pub const g = fn(cs: []Conn, i: usize, less: impl Fn(a: &Conn, b: &Conn): bool): bool {
    return less(cs[i], cs[(i + 1) * 2 - i - 2]);
};
pub const h = fn(p: &Pair, q: &Pair, n: i32): i32 {
    return both(p.a, q.a, (n + 1) * 2 - n) + @intFromBool(i32, p.n == (q.n + 1) * 2 - q.n);
};
)");
    rejects("const keep = fn(c: Conn, n: i32): i32 { return c.fd + n; };\n"
            "pub const f = fn(cs: []Conn, i: usize, n: i32): i32 {\n"
            "    return keep(cs[i], (n + 1) * 2 - n);\n};\n",
            2,
            18);
}

TEST_CASE("`@[move_only]` and `@[pinned]` apply to a type declared in a function body") {
    const auto codes{helpers::analysis_diagnostics(R"(
pub const f = fn(): i32 {
    @[move_only] const Local = struct { id: i32 };
    @[move_only] const Boxed = fn(comptime T: type): type { return struct { v: T }; };
    let a: Local = .{ .id = 1 };
    let b = a;
    let c: Boxed(i32) = .{ .v = 2 };
    let d = c;
    return b.id + d.v;
};
)")};
    REQUIRE(codes.errors.size() == 2);
    CHECK(codes.errors[0].get_error() == error::MOVE_ONLY_COPY);
    CHECK(codes.errors[1].get_error() == error::MOVE_ONLY_COPY);
}

TEST_CASE("A test's body can't copy a move-only value (#1468)") {
    rejects(R"(test "copy" {
    let c = open(1);
    let d = c;
    _ = &d;
}
)",
            2,
            4);
    accepts(R"(test "move" {
    let c = open(1);
    let d = move c;
    _ = d.peek();
}
)");
}

TEST_CASE("A method that takes `self` by value moves the local it is called on") {
    const auto* binding{GENERATE("let c = open(1);", "let mut c = open(1);")};
    CAPTURE(binding);
    accepts(
        fmt::format("pub const f = fn(): i32 {{ {} let n = c.into_fd(); return n; }};\n", binding));
    accepts(fmt::format("pub const f = fn(k: bool): i32 {{ {} if (k) {{ return c.into_fd(); }} "
                        "return c.peek(); }};\n",
                        binding));

    const auto* after{GENERATE("c.into_fd()", "c.peek()", "take(move c)")};
    CAPTURE(after);
    CHECK(helpers::raised(
        fmt::format("{}pub const f = fn(): i32 {{ {} let n = c.into_fd(); return n + {}; }};\n",
                    PRELUDE,
                    binding,
                    after),
        error::READ_OF_UNDEFINED));

    CHECK(helpers::raised(
        fmt::format(
            "{}pub const f = fn(): i32 {{ {} defer _ = look(&c); let n = c.into_fd(); return n; "
            "}};\n",
            PRELUDE,
            binding),
        error::MOVE_UNDER_DEFER));
    CHECK(helpers::raised(
        fmt::format("{}pub const f = fn(): i32 {{ {} let mut n: i32 = 0; for (0..2) |_| "
                    "{{ n += c.into_fd(); }} return n; }};\n",
                    PRELUDE,
                    binding),
        error::READ_OF_UNDEFINED));
}

TEST_CASE("A by-value method can't take a value out from behind a reference or an element") {
    const auto* body{GENERATE("fn(c: &Conn): i32 { let n = c.into_fd(); return n; }",
                              "fn(c: ^Conn): i32 { let n = c.into_fd(); return n; }",
                              "fn(p: &mut Pair): i32 { let n = p.a.into_fd(); return n; }",
                              "fn(cs: []Conn): i32 { let n = cs[0].into_fd(); return n; }")};
    CAPTURE(body);
    CHECK(helpers::raised(fmt::format("{}pub const f = {};\n", PRELUDE, body),
                          error::MOVE_ONLY_COPY));
}

TEST_CASE("Moving a field leaves only that field undefined") {
    const auto* binding{GENERATE("let", "let mut")};
    CAPTURE(binding);
    const auto source{[&](std::string_view rest) {
        return fmt::format(
            "{}const Two = struct {{ a: Conn, in: Pair, n: i32 }};\n"
            "pub const f = fn(): i32 {{\n    {} t: Two = .{{ .a = open(1), .in = .{{ .a "
            "= open(2), .n = 3 }}, .n = 4 }};\n    {}\n}};\n",
            PRELUDE,
            binding,
            rest);
    }};
    SECTION("the other fields stay") {
        helpers::expect_accepted(
            source(GENERATE("return take(move t.a) + t.in.a.fd + t.n;",
                            "return take(move t.in.a) + t.in.n + look(&t.a);",
                            "let x = take(move t.a); return x + take(move t.in.a);",
                            "return t.a.into_fd() + t.in.a.into_fd();",
                            "let x = take(move t.a); return x + t.n;")));
    }
    SECTION("the field and the whole don't") {
        const auto* after{GENERATE("t.a.fd",
                                   "look(&t.a)",
                                   "take(move t.a)",
                                   "t.a.peek()",
                                   "take_two(move t)",
                                   "look_two(&t)",
                                   "t.a.into_fd()")};
        CAPTURE(after);
        CHECK(helpers::raised(source(fmt::format("let x = take(move t.a); return x + {};", after)) +
                                  "const take_two = fn(t: Two): i32 { return t.n; };\n"
                                  "const look_two = fn(t: &Two): i32 { return t.n; };\n",
                              error::READ_OF_UNDEFINED));
    }
    SECTION("a pending defer that uses it counts") {
        CHECK(helpers::raised(source("defer _ = look(&t.a); return take(move t.a);"),
                              error::MOVE_UNDER_DEFER));
        helpers::expect_accepted(source("defer _ = look(&t.in.a); return take(move t.a);"));
    }
}

TEST_CASE("A moved field can be written again, which makes the whole usable") {
    accepts(R"(pub const f = fn(): Pair {
    let mut p: Pair = .{ .a = open(1), .n = 1 };
    _ = take(move p.a);
    p.a = open(2);
    return p;
};
)");
    CHECK(helpers::raised(fmt::format("{}{}", PRELUDE, R"(pub const f = fn(c: bool): Pair {
    let mut p: Pair = .{ .a = open(1), .n = 1 };
    if (c) { _ = take(move p.a); }
    return p;
};
)"),
                          error::READ_OF_UNDEFINED));
}

TEST_CASE("Only a field of a plain struct the function owns can be moved out") {
    const auto* body{GENERATE("fn(p: &mut Pair): i32 { return take(move p.a); }",
                              "fn(p: ^mut Pair): i32 { return take(move p.a); }",
                              "fn(u: Either): i32 { return take(move u.a); }",
                              "fn(o: Owner): i32 { return take(move o.a); }")};
    CAPTURE(body);
    CHECK(helpers::raised(
        fmt::format("{}const Either = union(enum) {{ a: Conn, b: i32 }};\n"
                    "@[move_only] const Owner = struct {{ a: Conn, n: i32 }};\npub const f = {};\n",
                    PRELUDE,
                    body),
        error::ILLEGAL_MOVE));
}

TEST_CASE("`|move mut x|` takes the binding, and the body may change what it took") {
    accepts(R"(pub const f = fn(): i32 {
    let c = open(4);
    let close = fn(): i32 |move mut c| { c.close(); return c.fd; };
    return close();
};
)");
    CHECK(helpers::raised(fmt::format("{}{}", PRELUDE, R"(pub const f = fn(): i32 {
    let c = open(4);
    let close = fn(): void |move mut c| { c.close(); };
    close();
    return c.fd;
};
)"),
                          error::READ_OF_UNDEFINED));
}

TEST_CASE("`.await` moves the future it waits for") {
    constexpr std::string_view source{R"(
const two = async fn(x: i32): i32 {{ return x; }};
pub const f = async fn(): i32 {{
    {} a = two(1);
    let x = a.await;
    return x{};
}};
pub const main = fn(): void {{ let g = f(); _ = move g; }};
)"};
    const auto*                binding{GENERATE("let", "let mut")};
    helpers::expect_accepted(fmt::format(source, binding, ""));
    CHECK(helpers::raised(fmt::format(source, binding, " + a.await"), error::READ_OF_UNDEFINED));
}

TEST_CASE("Moving a value whose type has an error in it reports only that error") {
    CHECK(helpers::raised(R"(
const List = fn(comptime T: type): type { return struct { at: Missing(T), n: T }; };
pub const main = fn(): void { let mut b: List(i32) = undefined; b.n = 1; let y = move b; _ = y; };
)",
                          error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("A mark on a function whose `return` writes no type is refused") {
    const auto             refused{[](std::string_view source) {
        const auto found{helpers::analysis_diagnostics(source)};
        return found.errors.size() == 1 &&
               found.errors.begin()->get_error() == error::ILLEGAL_ATTRIBUTE;
    }};
    const std::string_view mark{GENERATE("@[move_only]", "@[must_release]")};
    CHECK(refused(fmt::format("{} pub const f = fn(): i32 {{ return 1; }};", mark)));
    CHECK(refused(fmt::format("{} pub const Box = fn(comptime T: type): type {{ const S = struct "
                              "{{ v: T }}; return S; }};",
                              mark)));
    // What a capture calls doesn't take the mark
    CHECK(helpers::analysis_diagnostics(
              fmt::format("pub const f = fn(): type {{ {} const mk = fn(): type |n = (fn(): i32 {{ "
                          "return 1; }})()| {{ return struct {{ v: [n]i32 }}; }}; return mk(); "
                          "}};",
                          mark))
              .errors.empty());
    // The `return` of a function inside it is that function's own
    CHECK(refused(fmt::format("{} pub const f = fn(): usize {{ const T = fn(): type {{ return "
                              "struct {{ v: i32 }}; }}; return @sizeOf(T()); }};",
                              mark)));
}

} // namespace ghoti::tests
