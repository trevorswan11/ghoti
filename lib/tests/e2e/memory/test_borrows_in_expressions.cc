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

namespace ghoti::tests {

namespace {

// A list whose items may move, and an item with methods that take it each way
constexpr std::string_view LIST{R"(
    const S = struct {
        v: i32,
        pub const add = fn(&self, n: i32): i32 { return self.v * 10 + n; };
        pub const by = fn(self, n: i32): i32 { return self.v * 10 + n; };
        pub const set = fn(&mut self, n: i32): i32 { self.v = n; return n; };
        pub const id2 = fn(n: i32): i32 { return n; };
        pub const with = fn(self, o: &S, n: i32): i32 { return self.v + o.v + n; };
    };
    const In = struct { s: S };
    const Buf = struct {
        p: ^mut In,
        n: i32,
        pub const items = fn(&mut? self): []mut? In { return @sliceFromPtr(self.p, 2); };
        pub const last = fn(&mut? self): &mut? In { return &mut? self.items()[1]; };
        pub const len = fn(&self): i32 { return self.n; };
    };
    // Writes over the first item, as memory given back may be
    const grow = fn(@[invalidates] b: &mut Buf): i32 { b.items()[0].s.v = 9; b.n += 1; return 1; };
    const same = fn(a: &S, n: i32): i32 { return a.v * 10 + n; };
    const id = fn(a: S, n: i32): i32 { return a.v * 10 + n; };
    const Pair = struct<'r> { a: &'r S, n: i32 };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut xs = [_]In{{ .{{ .s = .{{ .v = 3 }} }}, .{{ .s = .{{ .v = 4 }} }} }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 2 }};
            {}
        }};
    )",
                       LIST,
                       body);
}

} // namespace

TEST_CASE("A borrow made early in an expression ends with what a later part moves") {
    const std::string_view body{GENERATE(
        // A receiver, however it is reached
        "return b.items()[0].s.add(grow(&mut b));",
        "return b.last().s.add(grow(&mut b));",
        "return b.last().s.set(grow(&mut b));",
        "let all = b.items(); return all[0].s.add(grow(&mut b));",
        // An argument, with paths that meet after it
        "return same(&b.items()[0].s, grow(&mut b));",
        "return same(&b.items()[0].s, if (b.n == 2) grow(&mut b) else 2);",
        "return same(&b.items()[0].s, if (b.n == 2) 2 else grow(&mut b));",
        "return same(&b.last().s, match (b.n) { 2 => grow(&mut b), _ => 0 });",
        "return same(b.last().s, blk: { if (b.n == 2) break :blk grow(&mut b); break :blk 0; });",
        // What a literal holds
        "let p: Pair = .{ .a = &b.last().s, .n = if (b.n == 2) grow(&mut b) else 2 }; return "
        "p.a.v;",
        // What a store goes through
        "*b.last() = if (b.n == 2) In{ .s = .{ .v = grow(&mut b) } } else In{ .s = .{ .v = 1 } };"
        "return 0;",
        "b.last().s.v = if (b.n == 2) grow(&mut b) else 2; return 0;",
        "b.last().s.v += if (b.n == 2) grow(&mut b) else 2; return 0;",
        // One of several turns
        "let mut n: i32 = 0; for (0..2) |i| { n += b.last().s.add(if (i == 1) grow(&mut b) else "
        "2); }"
        "return n;",
        // An argument beside a receiver that was copied
        "let c: S = .{ .v = 1 }; return c.with(&b.last().s, if (b.n == 2) grow(&mut b) else 2);",
        // A receiver of a call that is itself an argument
        "return id(.{ .v = 1 }, b.last().s.add(grow(&mut b)));")};
    CAPTURE(body);
    CHECK(helpers::raised(program(body), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("What nothing moves stays borrowed for the rest of an expression") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"return b.last().s.add(b.len());", 42},
        {"return b.last().s.add(b.last().s.v);", 44},
        {"return same(&b.last().s, if (b.n == 2) b.len() else 3);", 42},
        {"return b.last().s.v + grow(&mut b);", 5},
        {"b.last().s.v = b.len(); return b.last().s.v;", 2},
        {"b.last().s.v += b.items()[0].s.v; return b.last().s.v;", 7},
        // Borrowed again after what moved it
        {"let n = grow(&mut b); return b.last().s.add(n);", 41},
        {"return grow(&mut b) + b.last().s.add(1);", 42},
        {"let mut n: i32 = 0; for (0..2) |_| { n += grow(&mut b); n += b.last().s.add(0); } return "
         "n;",
         82},
        // The list itself stays where it is
        {"return id(.{ .v = b.n }, grow(&mut b));", 21},
        // A path that leaves
        {"for (0..2) |_| { _ = b.last().s.add(if (b.n == 2) { _ = grow(&mut b); continue; } else "
         "1); }"
         "return b.last().s.v;",
         4},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("A receiver taken by value is copied before the arguments run") {
    const std::string_view when{GENERATE("run", "comptime run")};
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"let mut s: S = .{ .v = 3 }; return s.by(s.set(5));", 35},
        {"let mut s: S = .{ .v = 3 }; return id(s, s.set(5));", 35},
        {"let mut s: In = .{ .s = .{ .v = 3 } }; return s.s.by(s.s.set(5));", 35},
        {"let mut xs = [_]S{ .{ .v = 3 } }; return xs[0].by(xs[0].set(5));", 35},
        {"let mut xs = [_]S{ .{ .v = 3 } }; let r = &mut xs; return r[0].by(r[0].set(5));", 35},
        {"let mut s: S = .{ .v = 3 }; let r = &s; return r.by(s.set(5));", 35},
        {"let mut s: S = .{ .v = 3 }; let r = ^s; return r.by(s.set(5));", 35},
        {"let mut s: S = .{ .v = 3 }; return s.by(blk: { s.v = 4; break :blk 6; });", 36},
        {"let mut s: S = .{ .v = 3 }; return s.by(if (s.set(5) == 5) 1 else 2);", 31},
        // One call in another, whose arguments start at the same place
        {"let mut s: S = .{ .v = 3 }; return s.by(s.by(s.set(5)));", 65},
        {"let mut a: S = .{ .v = 3 }; let mut s: S = .{ .v = 4 }; return a.by(s.by(s.set(5)));",
         75},
        {"let mut s: S = .{ .v = 3 }; return S.id2(s.by(s.set(5)));", 35},
        // Each turn copies it again
        {"let mut s: S = .{ .v = 1 }; let mut n: i32 = 0;"
         "for (0..3) |_| { n += s.by(s.set(s.v + 1)); } return n;",
         69},
        {"let mut s: S = .{ .v = 1 }; let mut n: i32 = 0;"
         "unroll for (0..3) |_| { n += s.by(s.set(s.v + 1)); } return n;",
         69},
        // One by reference sees what they did
        {"let mut s: S = .{ .v = 3 }; return s.add(s.set(5));", 55},
    }))};
    CAPTURE(when, body);
    CHECK(helpers::compile_and_run(fmt::format("{} const run = fn(): i32 {{ {} }};"
                                               "pub const main = fn(): i32 {{ return {}(); }};",
                                               LIST,
                                               body,
                                               when)) == wanted);
}

TEST_CASE("One that is copied first asks nothing of where it was") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"return b.items()[0].s.by(grow(&mut b));", 31},
        {"return b.last().s.by(if (b.n == 2) grow(&mut b) else 2);", 41},
        {"let r = &b.items()[0].s; return r.by(grow(&mut b));", 31},
        {"return id(b.items()[0].s, grow(&mut b));", 31},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);

    // What the copy itself borrows has to last
    CHECK(helpers::raised(
        program("const V = struct<'r> { s: &'r S,"
                " const by = fn(self, n: i32): i32 { return self.s.v + n; }; };"
                "let mut v = [_]V{ .{ .s = &b.last().s } }; return v[0].by(grow(&mut b));"),
        sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A by-value receiver of an interface's or a generic method is copied first") {
    CHECK(helpers::compile_and_run(R"(
        const By = interface { pub const by = fn(self, n: i32): i32; };
        const Set = interface { pub const set = fn(&mut self, n: i32): i32; };
        const S = struct { v: i32,
            pub const any = fn(self, n: auto): i32 { return self.v * 10 + n; }; };
        impl By for S { pub const by = fn(self, n: i32): i32 { return self.v * 10 + n; }; }
        impl Set for S { pub const set = fn(&mut self, n: i32): i32 { self.v = n; return n; }; }
        const f = fn(comptime T: type, x: &mut T): i32 where T: builtin.Copy + By + Set { return x.by(x.set(7)); };
        pub const main = fn(): i32 {
            let mut a: S = .{ .v = 3 }; let mut b: S = .{ .v = 4 };
            return a.by(a.set(5)) + b.any(b.set(6)) + f(S, &mut a);
        };
    )") == 35 + 46 + 57);
}

TEST_CASE("A receiver that is copied first has to hold a value by then") {
    CHECK(helpers::raised(
        program("let mut s: S = undefined; return s.by(blk: { s = .{ .v = 3 }; break :blk 5; });"),
        sema::error::READ_OF_UNDEFINED));
    CHECK(helpers::compile_and_run(program("let mut s: S = undefined; s = .{ .v = 3 }; return "
                                           "s.by(blk: { s.v = 4; break :blk 5; });")) == 35);
}

TEST_CASE("Indexing that may move a list ends what was borrowed for a store before it") {
    const std::string_view value{GENERATE("x[0]", "x.view()[0]", "x[0..1][0]")};
    CAPTURE(value);
    CHECK(helpers::raised(fmt::format(R"({}
        const X = struct<'r> {{ b: &'r mut Buf }};
        impl builtin.Indexable for X {{
            const Item = In;
            pub const view = fn(&mut? self): []mut? In {{ _ = grow(self.b); return self.b.items(); }};
        }}
        pub const main = fn(): i32 {{
            let mut xs = [_]In{{ .{{ .s = .{{ .v = 3 }} }}, .{{ .s = .{{ .v = 4 }} }} }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 2 }};
            let x: X = .{{ .b = &mut b }};
            b.items()[0] = {};
            return 0;
        }};
    )",
                                      LIST,
                                      value),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A call through `dyn` finds its method before an argument that branches") {
    const auto [given, wanted]{GENERATE(table<std::string_view, u32>({
        {"if (n == 1) other(&mut a) else 3", 14},
        {"if (n == 2) other(&mut a) else 3", 13},
        {"d.add(if (n == 1) 2 else 3)", 22},
    }))};
    CAPTURE(given);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Add = interface {{ pub const add = fn(&self, n: i32): i32; }};
        const S = struct {{ v: i32 }};
        impl Add for S {{ pub const add = fn(&self, n: i32): i32 {{ return self.v * 10 + n; }}; }}
        const other = fn(s: &mut S): i32 {{ _ = s; return 4; }};
        const run = fn(n: i32): i32 {{
            let mut a: S = .{{ .v = 0 }}; let s: S = .{{ .v = 1 }}; let d: &dyn Add = &s;
            _ = &mut a;
            return d.add({});
        }};
        pub const main = fn(): i32 {{ return run(1); }};
    )",
                                               given)) == wanted);
}

} // namespace ghoti::tests
