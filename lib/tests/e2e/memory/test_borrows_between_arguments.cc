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

// Functions given a buffer to read and one to change, which may be the same
[[nodiscard]] auto program(std::string_view body, std::string_view between = "0") -> std::string {
    return fmt::format(R"(
        const Buf = struct {{
            p: ^mut i32,
            n: i32,
            @[invalidates] pub const grow = fn(&mut self): void {{ self.n += 1; self.items()[0] = self.n; }};
            pub const items = fn(&mut? self): []mut? i32 {{ return @sliceFromPtr(self.p, 2); }};
            // Reads the other after it changed itself
            @[invalidates] pub const add = fn(&mut self, o: &Buf): i32 {{
                let s = o.items(); self.grow(); return s[0]; }};
        }};
        const Far = struct<'r> {{ b: &'r mut Buf }};
        const Pair = struct {{ a: Buf, b: Buf }};
        const apart = fn(a: &Pair, @[invalidates] b: &mut Pair): i32 {{
            let s = a.a.items(); b.b.grow(); return s[0]; }};
        const alike = fn(a: &Pair, @[invalidates] b: &mut Pair): i32 {{
            let s = a.b.items(); b.b.grow(); return s[0]; }};
        const looped = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{
            let mut saved: []i32 = a.items();
            for (0..2) |i| {{
                let fresh = a.items();
                if (i == 0) {{ saved = fresh; b.grow(); }} else {{ return saved[0]; }}
            }}
            return 0;
        }};
        const recur = fn(a: &Buf, @[invalidates] b: &mut Buf, @[invalidates] c: &mut Buf, n: i32): i32 {{
            if (n > 0) {{ return recur(a, c, b, n - 1); }}
            let s = a.items(); b.grow(); return s[0];
        }};
        const get = fn(p: &Pair): &Buf {{ return &p.a; }};
        const picked = fn(a: &Pair, @[invalidates] b: &mut Pair): i32 {{
            let s = get(a).items(); b.a.grow(); return s[0]; }};
        const ping = fn(a: &Buf, @[invalidates] b: &mut Buf, @[invalidates] c: &mut Buf, n: i32): i32 {{
            if (n > 0) {{ return pong(a, c, b, n - 1); }}
            return 0;
        }};
        const pong = fn(a: &Buf, @[invalidates] b: &mut Buf, @[invalidates] c: &mut Buf, n: i32): i32 {{
            if (n > 0) {{ return ping(a, c, b, n - 1); }}
            let s = a.items(); b.grow(); return s[0];
        }};
        const even = fn(@[invalidates] b: &mut Buf, n: i32): i32 {{
            if (n > 0) {{ return odd(b, b, n - 1); }}
            return 1;
        }};
        const odd = fn(a: &Buf, @[invalidates] b: &mut Buf, n: i32): i32 {{
            let s = a.items(); let m = {}; return m + s[0];
        }};
        const late = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{ let s = a.items(); b.grow(); return s[0]; }};
        const some = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{
            let s = a.items(); if (b.n == 0) {{ b.grow(); }} return s[0]; }};
        const early = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{ let n = a.items()[0]; b.grow(); return n; }};
        const again = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{ b.grow(); return a.items()[0]; }};
        const passes = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{ return late(a, b); }};
        const far = fn(a: &Buf, f: &mut Far): i32 {{ let s = a.items(); f.b.grow(); return s[0]; }};
        const walk = gen fn(b: &Buf): i32 {{ for (b.items()) |x| {{ yield x; }} }};
        const pull = fn(a: &Buf, @[invalidates] b: &mut Buf): i32 {{
            let mut g = walk(a); _ = g.next(); b.grow(); return g.next()!; }};
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }}; let mut ys = [_]i32{{ 3, 4 }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 5 }}; let mut c: Buf = .{{ .p = ^mut ys[0], .n = 8 }};
            _ = &mut b; _ = &mut c;
            {}
        }};
    )",
                       between,
                       body);
}

} // namespace

TEST_CASE(
    "What reads by one argument past a change by another isn't given one thing for both (#1811)") {
    const std::string_view body{GENERATE(
        "return late(&b, &mut b);",
        "return some(&b, &mut b);",
        "return passes(&b, &mut b);",
        "return pull(&b, &mut b);",
        "return b.add(&b);",
        "let r = &mut b; return late(r, r);",
        "let mut f: Far = .{ .b = &mut b }; return far(&b, &mut f);",
        "let mut p: Pair = .{ .a = b, .b = c }; return late(&p.a, &mut p.a);",
        "let mut p: Pair = .{ .a = b, .b = c }; return alike(&p, &mut p);",
        "let mut p: Pair = .{ .a = b, .b = c }; return picked(&p, &mut p);",
        "return looped(&b, &mut b);",
        // By way of a call of itself that gives them in another order
        "return recur(&b, &mut c, &mut b, 1);",
        // Or of another that calls it back, whichever is read first
        "return ping(&b, &mut c, &mut b, 2);",
        "return pong(&b, &mut b, &mut c, 2);",
        // Nor what a closure stores of one capture in another
        "let mut s: []i32 = c.items(); let f = fn(): void |&mut s, &mut b| { s = b.items(); "
        "b.grow(); };"
        "f(); return s[0];",
        // In an earlier turn of a loop that lends it anew
        "let mut s: []i32 = c.items(); let f = fn(n: i32): void |&mut s, &mut b| { let mut i: i32 "
        "= 0; loop { let x = b.items(); if (i == n) { return; } s = x; b.grow(); i += 1; } }; "
        "f(1); return s[0];",
        "let mut s: []i32 = c.items(); let f = fn(): void |&mut s, &b| { s = b.items(); }; f();"
        "b.grow(); return s[0];")};
    CAPTURE(body);
    CHECK(helpers::raised(program(body), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A call in a cycle is refused by what the others in it turn out to do") {
    const std::string_view run{"return even(&mut b, 1);"};
    // The change is in `even`, by way of its call back, and the read is in `odd`
    CHECK(helpers::raised(program(run, "(if (n > 0) even(b, n) else 0); b.grow()"),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program(run)) == 1);
}

TEST_CASE("One thing is given twice to what reads it before the change, or anew") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"return early(&b, &mut b);", 1},
        {"return again(&b, &mut b);", 6},
        {"return late(&b, &mut c);", 1},
        {"return ping(&b, &mut b, &mut c, 1);", 1},
        {"return pong(&b, &mut c, &mut b, 1);", 0},
        {"let mut d: Buf = .{ .p = c.p, .n = 0 }; _ = &mut d; return ping(&b, &mut c, &mut d, 2);",
         0},
        {"let mut d: Buf = .{ .p = c.p, .n = 0 }; _ = &mut d; return pong(&b, &mut c, &mut d, 2);",
         1},
        {"return c.add(&b);", 1},
        {"let mut f: Far = .{ .b = &mut c }; return far(&b, &mut f);", 1},
        {"let mut p: Pair = .{ .a = b, .b = c }; return late(&p.a, &mut p.b);", 1},
        {"let mut p: Pair = .{ .a = b, .b = c }; return apart(&p, &mut p);", 1},
        {"let mut d: Buf = .{ .p = b.p, .n = 0 }; _ = &mut d; return recur(&b, &mut c, &mut c, 1);",
         1},
        {"let mut s: []i32 = c.items(); let f = fn(): void |&mut s, &mut b| { b.grow(); s = "
         "b.items(); };"
         "f(); return s[0];",
         6},
        {"let mut s: []i32 = c.items(); let f = fn(n: i32): void |&mut s, &mut b| { let mut i: i32 "
         "= 0; loop { let x = b.items(); s = x; if (i == n) { return; } b.grow(); i += 1; } }; "
         "f(1); return s[0];",
         6},
        {"let mut s: []i32 = c.items(); let f = fn(): void |&mut s, &b| { s = b.items(); }; "
         "b.grow(); f();"
         "return s[0];",
         6},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

} // namespace ghoti::tests
