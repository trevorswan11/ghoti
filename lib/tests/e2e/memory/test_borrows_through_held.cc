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

// A buffer whose items may move, what holds a borrow of one, and what gives its items on
constexpr std::string_view HOLDERS{R"(
    const Buf = struct {
        p: ^mut i32,
        n: i32,
        @[invalidates] pub const grow = fn(&mut self): void { _ = self; };
        pub const items = fn(&mut? self): []mut? i32 { return @sliceFromPtr(self.p, 2); };
    };
    const X = struct<'r> {
        owner: &'r mut Buf,
        pub const peek = fn(&self): []i32 { return self.owner.items(); };
        pub const long = fn(&self): []'r i32 { return self.owner.items(); };
        pub const buf = fn(&self): &'r mut Buf { return self.owner; };
        pub const grow = fn(&mut self): void { self.owner.grow(); };
    };
    const View = struct<'r> {
        owner: &'r Buf,
        pub const peek = fn(&self): []i32 { return self.owner.items(); };
    };
    const Outer = struct<'a, 'b> {
        x: &'a mut X<'b>,
        pub const peek = fn(&self): []i32 { return self.x.peek(); };
    };
    const Cursor = struct<'r> {
        at: []'r i32,
        pub const step = fn(&self): i32 { return self.at[0]; };
    };
    const Kept = struct<'k> {
        s: []'k i32,
        pub const set = fn(&mut self, x: &'k X): void { self.s = x.peek(); };
    };
    const first = fn(x: &X): &i32 { return &x.peek()[0]; };
    const some = fn(x: &X): builtin.Option(&i32) { return .some(&x.peek()[0]); };
    const cursor = fn<'r>(x: &'r X): Cursor<'r> { return .{ .at = x.peek() }; };
    const grow = fn(x: &mut X): void { x.owner.grow(); };
    const eat = fn(x: X): void { x.owner.grow(); };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            let mut buf: Buf = .{{ .p = ^mut xs[0], .n = 5 }};
            let mut other: Buf = .{{ .p = ^mut xs[1], .n = 6 }};
            let mut x: X = .{{ .owner = &mut buf }};
            _ = &mut other;
            _ = &mut x;
            {}
        }};
    )",
                       HOLDERS,
                       body);
}

} // namespace

TEST_CASE("A borrow reached through a held borrow ends when what is held may move (#1799)") {
    const std::string_view taken{GENERATE("&buf.items()[0]",
                                          "&x.peek()[0]",
                                          "&x.long()[0]",
                                          "&x.owner.items()[0]",
                                          "&View{ .owner = &buf }.peek()[0]",
                                          "&Outer{ .x = &mut x }.peek()[0]",
                                          "first(&x)",
                                          "fn(): &i32 { return &x.peek()[0]; }()")};
    const std::string_view changed{GENERATE("x.grow();",
                                            "grow(&mut x);",
                                            "eat(x);",
                                            "x.owner.grow();",
                                            "x.buf().grow();",
                                            "buf.grow();")};
    CAPTURE(taken, changed);
    const auto kept{fmt::format("let kept = {};", taken)};
    CHECK(helpers::raised(program(fmt::format("{} {} return kept;", kept, changed)),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program(fmt::format("{} {} return 1;", kept, changed))) == 1);
}

TEST_CASE("A value made of what a held borrow gives ends with it too") {
    const auto [made, used]{GENERATE(table<std::string_view, std::string_view>({
        {"let c = cursor(&x);", "return c.step();"},
        {"let c: Cursor = .{ .at = x.peek() };", "return c.at[0];"},
        {"let mut k: Kept = .{ .s = xs[..] }; k.set(&x);", "return k.s[0];"},
        {"let k = some(&x);", "return *k!;"},
    }))};
    CAPTURE(made, used);
    CHECK(helpers::raised(program(fmt::format("{} buf.grow(); {}", made, used)),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program(fmt::format("{} {}", made, used))) == 1);
}

TEST_CASE("A held borrow says nothing of what it doesn't lead to") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"let kept = &x.peek()[0]; other.grow(); return kept;", 1},
        {"let kept = &x.peek()[0]; _ = x.long(); buf.n = 3; return kept;", 1},
        {"let kept = x.peek()[0]; buf.grow(); return kept;", 1},
        {"let held = x.buf(); held.grow(); buf.grow(); x.grow(); return held.n;", 5},
        {"let held = &x.owner.n; x.grow(); return held;", 5},
        {"let c = cursor(&x); let n = c.step(); buf.grow(); return n;", 1},
        {"let mut i: i32 = 0; while (i < 3) { let kept = &x.peek()[0]; i += kept; x.grow(); } "
         "return i;",
         3},
        {"let y: Outer = .{ .x = &mut x }; y.x.grow(); y.x.owner.grow(); return y.peek()[0];", 1},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("A body that is given the holder ends such a borrow as its caller would") {
    const auto [given, call]{GENERATE(table<std::string_view, std::string_view>({
        {"const go = fn(x: &mut X): i32 {{ {} }};", "go(&mut x)"},
        {"const go = fn(g: X): i32 {{ let x = &g; {} }};", "go(x)"},
        {"const go = fn(x: &mut auto): i32 {{ {} }};", "go(&mut x)"},
        {"const Hub = struct<'h, 'r> {{ of: &'h mut X<'r>, pub const go = fn(&self): i32 "
         "{{ let x = self.of; {} }}; }};",
         "Hub{ .of = &mut x }.go()"},
    }))};
    const auto [body, sound]{GENERATE(table<std::string_view, bool>({
        {"let kept = &x.peek()[0]; x.owner.grow(); return *kept;", false},
        {"let kept = &x.peek()[0]; x.buf().grow(); return *kept;", false},
        {"let kept = first(x); eat(.{ .owner = x.owner }); return *kept;", false},
        {"let kept = &x.owner.items()[0]; x.buf().grow(); return *kept;", false},
        {"let kept = x.peek()[0]; x.owner.grow(); return kept + x.peek()[0] - 1;", true},
        {"let kept = x.buf(); x.owner.grow(); return kept.n - 4;", true},
    }))};
    CAPTURE(given, body);
    const auto source{fmt::format(
        "{} {}", fmt::format(fmt::runtime(given), body), program(fmt::format("return {};", call)))};
    if (sound) {
        CHECK(helpers::compile_and_run(source) == 1);
    } else {
        CHECK(helpers::raised(source, sema::error::BORROW_OUTLIVED));
    }
}

TEST_CASE("Two borrows under one region are told apart by the fields that hold them") {
    // One given whole is told apart from what lies behind the other
    CHECK(helpers::compile_and_run(
              fmt::format("const Both = struct<'r> {{ a: &'r mut Buf, b: &'r mut X<'r>,"
                          "pub const of = fn(&self): &'r mut Buf {{ return self.a; }}; }}; {}",
                          program("let both: Both = .{ .a = &mut other, .b = &mut x };"
                                  "let held = both.of(); other.grow(); return held.n;"))) == 6);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Two = struct<'r> {{ a: &'r mut Buf, b: &'r mut Buf }};
        const go = fn(t: &mut Two): i32 {{
            let kept = &t.a.items()[0];
            t.b.grow();
            return *kept;
        }};
        {}
    )",
                                               program("let mut t: Two = .{ .a = &mut buf, .b = "
                                                       "&mut other }; return go(&mut t);"))) == 1);
}

TEST_CASE("What a holder gives of its own, or of another borrow, outlives a change to the first") {
    const auto [type, use]{GENERATE(table<std::string_view, std::string_view>({
        // Its own field
        {"const Own = struct { n: i32 }; const H = struct<'r> { b: &'r mut Buf, own: Own,"
         "pub const at = fn(&self): &Own { return &self.own; };"
         "pub const put = fn(&mut self): void { self.b.grow(); self.own.n += 1; }; };",
         "let mut h: H = .{ .b = &mut buf, .own = .{ .n = 6 } }; let kept = h.at(); h.put();"
         "return kept.n;"},
        // Itself, as a builder does
        {"const H = struct<'r> { b: &'r mut Buf, own: i32,"
         "@[discardable] pub const add = fn(&mut self): &mut H<'r> { self.b.grow(); self.own += 1; "
         "return self; }; };",
         "let mut h: H = .{ .b = &mut buf, .own = 4 }; let kept = h.add(); h.add(); kept.add();"
         "return h.own;"},
        // Something behind a second borrow, under two regions and under one
        {"const H = struct<'s, 'r> { src: []'s i32, b: &'r mut Buf,"
         "pub const next = fn(&mut self): []i32 { self.b.grow(); return self.src[0..1]; }; };",
         "let seven = [_]i32{ 7 }; let mut h: H = .{ .src = seven[..], .b = &mut buf };"
         "let kept = h.next(); _ = h.next(); return kept[0];"},
        {"const H = struct<'r> { src: []'r i32, b: &'r mut Buf,"
         "pub const next = fn(&mut self): []'r i32 { self.b.grow(); return self.src[0..1]; }; };",
         "let seven = [_]i32{ 7 }; let mut h: H = .{ .src = seven[..], .b = &mut buf };"
         "let kept = h.next(); _ = h.next(); return kept[0];"},
        // One capture of a closure's, where it changes another
        {"",
         "let n: i32 = 7; let get = fn(): &i32 |&n, &mut buf| { buf.grow(); return &n; };"
         "let kept = get(); _ = get(); return *kept;"},
        {"",
         "let get = fn(): &i32 |&x, &mut other| { other.grow(); return first(&x); };"
         "let kept = get(); other.grow(); return *kept + 6;"},
    }))};
    CAPTURE(type, use);
    const auto whole{program(use)};
    CHECK(helpers::compile_and_run(std::string{type} + whole) == 7);
}

TEST_CASE("What a loop walks is still ended where only one path in it may move it") {
    const std::string_view walked{GENERATE("buf.items()", "x.peek()", "buf.items()[..]")};
    const std::string_view change{GENERATE("if (v == 1) { buf.grow(); }",
                                           "match (v) { 1 => buf.grow(), _ => {} }",
                                           "for (0..1) |_| { buf.grow(); }")};
    CAPTURE(walked, change);
    CHECK(helpers::raised(program(fmt::format("let mut n: i32 = 0; for ({}) |v| {{ {} n += v; }}"
                                              "return n;",
                                              walked,
                                              change)),
                          sema::error::BORROW_OUTLIVED));
    // One it leaves by reads nothing of it again
    CHECK(helpers::compile_and_run(program(
              fmt::format("let mut n: i32 = 0; for ({}) |v| {{ n += v; if (v == 1) {{ buf.grow(); "
                          "break; }} }} buf.grow(); return n;",
                          walked))) == 1);
}

TEST_CASE("An item isn't written to once working out its value may have moved it") {
    const std::string_view to{GENERATE("buf.items()[0]", "list[0]")};
    const std::string_view value{GENERATE(
        "= more(&mut buf);", "+= more(&mut buf);", "= if (buf.n == 5) more(&mut buf) else 1;")};
    CAPTURE(to, value);
    const auto source{[&](std::string_view how) {
        return fmt::format(R"(
            const more = fn(@[invalidates] b: &mut Buf): i32 {{ b.grow(); return 7; }};
            const same = fn(b: &mut Buf): i32 {{ return b.n; }};
            const List = struct<'r> {{ b: &'r mut Buf }};
            impl<'r> builtin.Indexable for List<'r> {{
                const Item = i32;
                pub const view = fn(&mut? self): []mut? i32 {{ return self.b.items(); }};
            }}
            {})",
                           program(fmt::format("let mut list: List = .{{ .b = &mut buf }};"
                                               "_ = &mut list; {} {} return buf.items()[0];",
                                               to,
                                               how)));
    }};
    CHECK(helpers::raised(source(value), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(source("= same(&mut buf);")) == 5);
}

TEST_CASE("A failure that `?` gives back leads where the body it came from says") {
    const std::string_view how{
        GENERATE("return .ok(low(h)? + 1);",
                 "return match (low(h)) { .ok(|n|) => .ok(n), .err(|e|) => .err(e) };",
                 "let f = fn(): builtin.Result(i32, &i32) { return .ok(low(h)?); }; return f();")};
    CAPTURE(how);
    const auto source{[&](std::string_view change) {
        return fmt::format(
            R"(
            const low = fn(h: &X): builtin.Result(i32, &i32) {{ return .err(&h.owner.items()[0]); }};
            const high = fn(h: &X): builtin.Result(i32, &i32) {{ {} }};
            {})",
            how,
            program(fmt::format("let kept = match (high(&x)) {{ .ok(|_|) => return 9, "
                                ".err(|e|) => e }}; {} return *kept;",
                                change)));
    }};
    CHECK(helpers::raised(source("x.grow();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(source("other.grow();")) == 1);
}

TEST_CASE("An `errdefer` may not move what the failure it runs for borrows") {
    const auto source{[](std::string_view first) {
        return fmt::format(
            "const low = fn(h: &X): builtin.Result(i32, &i32) {{ return .err(&h.owner.items()[0]); "
            "}};"
            "const high = fn(h: &mut X): builtin.Result(i32, &i32) {{ {} return .ok(low(h)? + 1); "
            "}};{}",
            first,
            program("return match (high(&mut x)) { .ok(|_|) => 9, .err(|e|) => *e };"));
    }};
    CHECK(helpers::raised(source("errdefer h.grow();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(source("errdefer h.owner.n += 1;")) == 1);
}

TEST_CASE("An item that holds items of its own is one place, however it is reached") {
    constexpr std::string_view rows{R"(
        const Rows = struct { all: [2]Buf };
        impl builtin.Indexable for Rows {
            const Item = Buf;
            pub const view = fn(&mut? self): []mut? Buf { return self.all[..]; };
        }
        const more = fn(@[invalidates] b: &mut Buf): i32 { b.grow(); return 4; };
    )"};
    const auto [body, wanted]{GENERATE(table<std::string_view, stdx::option<u32>>({
        {"let kept = &rows[0].items()[0]; _ = more(&mut rows[0]); return *kept;", stdx::none},
        {"let kept = &rows[0].items()[0]; rows[0].grow(); return *kept;", stdx::none},
        {"rows[0].items()[0] = more(&mut rows[0]); return 0;", stdx::none},
        {"let kept = rows[0].items()[0]; _ = more(&mut rows[0]); return kept;", 1U},
        {"let n = more(&mut rows[0]); rows[0].items()[0] = n; return rows[0].items()[0];", 4U},
    }))};
    CAPTURE(body);
    const auto source{
        std::string{rows} +
        program(fmt::format("let mut rows: Rows = .{{ .all = .{{ buf, other }} }}; {}", body))};
    if (wanted) {
        CHECK(helpers::compile_and_run(source) == *wanted);
    } else {
        CHECK(helpers::raised(source, sema::error::BORROW_OUTLIVED));
    }
}

TEST_CASE("A store to one field asks nothing of what the others beside it borrow") {
    CHECK(helpers::compile_and_run(fmt::format(
              "const Entry = struct<'r> {{ n: i32, s: []'r i32 }}; {}",
              program("let mut all = [_]Entry{ .{ .n = 0, .s = buf.items() } }; buf.grow();"
                      "all[0].n = 5; return all[0].n;"))) == 5);
}

} // namespace ghoti::tests
