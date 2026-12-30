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

// A reader that holds a list and a slice of it, both under one region
constexpr std::string_view READER{R"(
    const Buf = struct {
        p: ^mut i32,
        n: i32,
        @[invalidates] pub const grow = fn(&mut self): void { self.n += 1; self.items()[0] = self.n; };
        pub const items = fn(&mut? self): []mut? i32 { return @sliceFromPtr(self.p, 2); };
    };
    const E = enum { FULL };
    const Res = builtin.Result;
    const Reader = struct<'r> {
        buf: &'r mut Buf,
        cur: []'r i32,
        n: i32,
        pub const fill = fn(&mut self): void { self.buf.grow(); self.cur = self.buf.items(); };
        pub const via = fn(&mut self): void { self.fill(); };
        pub const point = fn(&mut self, c: bool): void { if (c) { self.cur = self.buf.items(); } };
        pub const next = fn(&mut self): i32 {
            if (self.n == 0) { self.buf.grow(); self.cur = self.buf.items(); }
            return self.cur[0];
        };
        // Leaves the slice as it was where it fails
        pub const attempt = fn(&mut self): Res(void, E) {
            self.buf.grow();
            if (self.n == 9) return .err(.FULL);
            self.cur = self.buf.items();
            return .ok({});
        };
        pub const passes = fn(&mut self): Res(i32, E) { self.attempt()?; return .ok(self.cur[0]); };
        pub const grow = fn(&mut self): void { self.buf.grow(); };
        pub const stale = fn(&mut self): i32 { self.buf.grow(); return self.cur[0]; };
        pub const later = fn(&mut self): i32 { self.grow(); return self.read(); };
        pub const both = fn(&mut self): i32 { self.grow(); self.fill(); return self.read(); };
        pub const clear = fn(&mut self): void { self.grow(); self.cur = NONE[..]; };
        pub const take = fn(&mut self): []'r i32 { self.fill(); return self.cur; };
        pub const read = fn(&self): i32 { return self.cur[0]; };
    };
    const NONE = [_]i32{ 90, 91 };
    const fill = fn(r: &mut Reader): void { r.buf.grow(); r.cur = r.buf.items(); };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 5 }};
            let mut r: Reader = .{{ .buf = &mut b, .cur = NONE[..], .n = 0 }};
            _ = &mut r;
            {}
        }};
    )",
                       READER,
                       body);
}

} // namespace

TEST_CASE("A slice that a method leaves in its struct ends with what it lies in (#1801)") {
    const std::string_view filled{GENERATE("r.fill();",
                                           "r.via();",
                                           "fill(&mut r);",
                                           "r.point(true);",
                                           "_ = r.next();",
                                           "r.attempt()!;",
                                           "_ = r.take();",
                                           "r.cur = b.items();",
                                           "let p = &mut r; p.fill();",
                                           "for (0..2) |_| { r.fill(); }")};
    const std::string_view changed{
        GENERATE("b.grow();", "r.buf.grow();", "r.grow();", "if (r.n == 0) { b.grow(); }")};
    const std::string_view used{GENERATE("r.cur[0]", "r.read()", "r.stale()", "r.later()")};
    CAPTURE(filled, changed, used);
    CHECK(helpers::raised(program(fmt::format("{} {} return {};", filled, changed, used)),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A method that fills its struct again leaves nothing stale") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"r.fill(); r.fill(); return r.cur[0];", 7},
        {"r.via(); r.via(); return r.read();", 7},
        {"fill(&mut r); fill(&mut r); return r.cur[0];", 7},
        {"for (0..3) |_| { r.fill(); r.n = r.cur[0]; } return r.n;", 8},
        {"_ = r.next(); _ = r.next(); return r.cur[0];", 7},
        {"r.attempt()!; r.attempt()!; return r.cur[0];", 7},
        {"_ = r.passes()!; return r.passes()!;", 7},
        {"let p = &mut r; p.fill(); p.fill(); return p.cur[0] + r.cur[0];", 14},
        {"r.fill(); _ = r.both(); return r.both();", 10},
        {"r.fill(); r.clear(); return r.cur[0];", 90},
        {"r.fill(); r.point(true); r.fill(); r.point(false); return r.cur[0];", 7},
        {"r.fill(); r.fill(); return r.take()[0];", 8},
        // One that never points into the buffer isn't told of it
        {"b.grow(); return r.stale();", 90},
        {"b.grow(); return r.later();", 90},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("A stale field asks nothing of the ones beside it") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"r.fill(); b.grow(); return r.buf.items()[0];", 7},
        {"r.fill(); b.grow(); r.buf.grow(); return r.buf.n;", 8},
        {"r.cur = b.items(); b.grow(); r.cur = b.items(); return r.cur[0];", 6},
        // Storing in it makes the whole usable again
        {"r.fill(); b.grow(); r.cur = NONE[..]; r.fill(); return r.cur[0];", 8},
        {"r.fill(); r.grow(); r.cur = NONE[..]; return r.read();", 90},
        {"let mut q: Reader = .{ .buf = &mut b, .cur = b.items(), .n = 0 }; q.fill();"
         "return q.cur[0];",
         6},
        {"let mut q: Reader = .{ .buf = &mut b, .cur = b.items(), .n = 0 }; b.grow();"
         "return q.buf.n;",
         6},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("Filling a struct again ends what was taken from it before") {
    const std::string_view body{GENERATE(
        "r.fill(); let c = r.cur; r.fill(); return c[0];",
        "let c = r.take(); r.fill(); return c[0];",
        "r.attempt()!; let c = r.cur; r.attempt()!; return c[0];",
        // Where filling it failed, it is as it was
        "r.fill(); match (r.attempt()) { .ok => {}, .err(|_|) => { return r.cur[0]; } } return 0;",
        "r.fill(); _ = r.attempt(); return r.cur[0];",
        // A method that reads what it left stale itself
        "r.fill(); return r.stale();",
        "r.fill(); return r.later();",
        // The whole is what a method is given, whatever it goes on to do
        "r.fill(); b.grow(); r.fill(); return 0;",
        "r.fill(); for (0..2) |_| { _ = r.cur[0]; r.grow(); } return 0;")};
    CAPTURE(body);
    CHECK(helpers::raised(program(body), sema::error::BORROW_OUTLIVED));
}

namespace {

// Ways to be left holding a slice, and to have the list changed after
constexpr std::string_view MORE{R"(
    const Two = struct<'r> {
        buf: &'r mut Buf, cur: []'r i32 = NONE[..], tok: []'r i32 = NONE[..],
        pub const new = fn(b: &'r mut Buf): Two<'r> { return .{ .buf = b, .cur = b.items() }; };
        pub const make = fn(b: &'r mut Buf): builtin.Option(Two<'r>) { return .some(.{ .buf = b, .cur = b.items() }); };
        pub const grow = fn(&mut self): void { self.buf.grow(); };
        pub const fill = fn(&mut self): void { self.buf.grow(); self.cur = self.buf.items(); };
        pub const skip = fn(&mut self): void {
            if (self.cur.len == 0) { self.buf.grow(); self.cur = self.buf.items(); }
            self.cur = self.cur[1..];
        };
        pub const late = fn(&mut self): void { self.cur = self.buf.items(); self.buf.grow(); };
        pub const after = fn(&mut self): void { defer { self.buf.grow(); } self.cur = self.buf.items(); };
        pub const same = fn(&mut self): void { self.buf.grow(); self.cur = self.cur; };
        pub const swap = fn(&mut self): void { let old = self.cur; self.fill(); self.tok = old; };
        pub const copy = fn(&mut self): void { self.tok = self.cur; };
        pub const whole = fn(&mut self): void { *self = .{ .buf = self.buf, .cur = self.buf.items() }; };
    };
    const Over = struct<'a, 'r> {
        of: &'a mut Two<'r>,
        pub const twice = fn(&mut self): i32 { self.of.fill(); self.of.fill(); return self.of.cur[0]; };
        pub const grow = fn(&mut self): void { self.of.buf.grow(); };
    };
    const Pair = struct<'r> { a: Two<'r>, b: Two<'r> };
    // Gives back what it is given with the fields the other way around
    const flip = fn(o: builtin.Option(Two)): Two { let v = o!; return .{ .buf = v.buf, .cur = v.tok, .tok = v.cur }; };
    const from = fn(_: &mut Two, b: &mut Two): void { b.buf.grow(); };
)"};

[[nodiscard]] auto with_two(std::string_view body) -> std::string {
    return fmt::format(
        "{} {}",
        program(fmt::format("let mut t: Two = .{{ .buf = &mut b }}; _ = &mut t; {}", body)),
        MORE);
}

} // namespace

TEST_CASE("A slice is followed into whatever its struct is made of, copied to or reached through") {
    const std::string_view body{GENERATE(
        "let mut q: Two = .new(&mut b); q.grow(); return q.cur[0];",
        "let mut q = Two.make(&mut b)!; q.grow(); return q.cur[0];",
        "t.fill(); let mut c = t; c.grow(); return c.cur[0];",
        "t.fill(); let mut c = t; c.grow(); return t.cur[0];",
        "t.fill(); let q = &mut t; q.fill(); b.grow(); return q.cur[0];",
        "t.late(); return t.cur[0];",
        "t.after(); return t.cur[0];",
        "t.fill(); t.same(); return t.cur[0];",
        "t.fill(); t.swap(); return t.tok[0];",
        "t.fill(); t.copy(); b.grow(); return t.tok[0];",
        "t.whole(); t.grow(); return t.cur[0];",
        "let mut o: Over = .{ .of = &mut t }; o.of.fill(); o.grow(); return o.of.cur[0];",
        "let mut o: Over = .{ .of = &mut t }; _ = o.twice(); o.grow(); return t.cur[0];",
        "t.fill(); let q = flip(.some(t)); b.grow(); return q.tok[0];",
        // By way of another argument
        "let mut u: Two = .{ .buf = &mut b }; t.fill(); from(&mut t, &mut u); return t.cur[0];",
        "for (0..2) |_| { t.fill(); let c = t.cur; for (0..2) |_| { t.fill(); } _ = c[0]; } return "
        "0;")};
    CAPTURE(body);
    CHECK(helpers::raised(with_two(body), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("Filling a struct again is fine by whatever way it is reached") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"for (0..2) |_| { t.fill(); for (0..2) |_| { t.fill(); } } return t.cur[0];", 11},
        {"for (0..2) |_| { t.fill(); if (b.n == 99) { continue; } t.fill(); } return t.cur[0];", 9},
        {"t.fill(); let q = &mut t; q.fill(); q.fill(); return q.cur[0];", 8},
        {"let mut o: Over = .{ .of = &mut t }; _ = o.twice(); return o.twice();", 9},
        {"t.skip(); t.skip(); return if (t.cur.len == 0) 4 else 5;", 4},
        {"let mut q: Two = .new(&mut b); q.fill(); q.fill(); return q.cur[0];", 7},
        {"t.fill(); let mut c = t; c.fill(); c.fill(); return c.cur[0];", 8},
        {"let mut ys = [_]i32{ 3, 4 }; let mut d: Buf = .{ .p = ^mut ys[0], .n = 20 };"
         "let mut p: Pair = .{ .a = .{ .buf = &mut b }, .b = .{ .buf = &mut d } };"
         "p.a.fill(); p.b.fill(); p.a.fill(); return p.b.cur[0] + p.a.cur[0];",
         28},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(with_two(body)) == wanted);
}

TEST_CASE("A method that reads through two borrows what it changed is refused itself") {
    CHECK(helpers::raised(with_two("return 0;") +
                              "const Bad = struct<'a, 'r> { of: &'a mut Two<'r>,"
                              " pub const wrong = fn(&mut self): i32 { self.of.fill(); "
                              "self.of.grow(); return self.of.cur[0]; }; };"
                              "const use = fn(x: &mut Bad): i32 { return x.wrong(); };",
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A slice kept in an element or a payload of the struct ends with what it lies in") {
    const auto                 with{[](std::string_view body, std::string_view after) {
        return fmt::format(R"(
            const Buf = struct {{ p: ^mut i32, n: i32,
                @[invalidates] pub const grow = fn(&mut self): void {{
                    self.n += 1; self.items()[0] = self.n; }};
                pub const items = fn(&mut? self): []mut? i32 {{ return @sliceFromPtr(self.p, 2); }};
            }};
            const Kind = union<'r>(enum) {{ some: []'r i32, none: void }};
            const Keep = struct<'r> {{ b: &'r mut Buf, all: [2][]'r i32, kind: Kind<'r>,
                @[invalidates] pub const run = fn(&mut self, i: usize): i32 {{ _ = i; {} }};
            }};
            pub const main = fn(): i32 {{
                let mut xs = [_]i32{{ 1, 2 }}; let ys = [_]i32{{ 7 }};
                let mut b: Buf = .{{ .p = ^mut xs[0], .n = 5 }};
                let mut k: Keep = .{{ .b = &mut b, .all = .{{ ys[..], ys[..] }}, .kind = .none }};
                let n = k.run(1); return {};
            }};
        )",
                           body,
                           after);
    }};
    constexpr std::string_view STORE{"self.all[0] = self.b.items(); self.b.grow(); "};
    constexpr std::string_view ANY{"self.all[i] = self.b.items(); self.b.grow(); "};
    constexpr std::string_view KIND{"self.kind = .{ .some = self.b.items() }; self.b.grow(); "};
    const auto bad{[&](std::string_view first, std::string_view body, std::string_view after) {
        CAPTURE(first, body, after);
        CHECK(helpers::raised(with(fmt::format("{}{}", first, body), after),
                              sema::error::BORROW_OUTLIVED));
    }};
    bad(STORE, "return self.all[0][0];", "n");
    bad(STORE, "return self.all[i][0];", "n");
    bad(ANY, "return self.all[i][0];", "n");
    bad(ANY, "return self.all[0][0];", "n");
    bad(KIND, "return match (self.kind) { .some(|s|) => s[0], .none => 0 };", "n");
    bad(STORE, "return 0;", "n + k.all[0][0]");
    bad(ANY, "return 0;", "n + k.all[1][0]");
    bad(KIND, "return 0;", "match (k.kind) { .some(|s|) => s[0], .none => n }");

    const auto good{
        [&](std::string_view first, std::string_view body, std::string_view after, u32 is) {
            CAPTURE(first, body, after);
            CHECK(helpers::compile_and_run(with(fmt::format("{}{}", first, body), after)) == is);
        }};
    good(STORE, "return self.all[1][0];", "n", 7);
    good(STORE, "self.all[0] = self.b.items(); return self.all[0][0];", "n", 6);
    good(STORE, "self.all[0] = self.b.items(); return 0;", "k.all[0][0] + n", 6);
    good(KIND, "self.kind = .none; return 3;", "n", 3);
}

} // namespace ghoti::tests
