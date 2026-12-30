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

} // namespace ghoti::tests
