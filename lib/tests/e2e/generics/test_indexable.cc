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

// A list that counts how often it is viewed, one read through a pointer, and one of move-only items
constexpr std::string_view LISTS{R"(
let mut views: i32 = 0;
const List = struct {
    xs: [4]i32,
    len: usize,
};
impl builtin.Indexable for List {
    const Item = i32;
    pub const view = fn(&mut? self): []mut? i32 {
        if !comptime { views += 1; }
        return self.xs[0..self.len];
    };
}
const list = fn(): List { return .{ .xs = .{ 1, 2, 3, 0 }, .len = 3 }; };
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{LISTS} + std::string{body});
}

[[nodiscard]] auto raises(std::string_view body, sema::error code) -> bool {
    return helpers::raised(std::string{LISTS} + std::string{body}, code);
}

} // namespace

TEST_CASE("A type with a `view` is indexed, sliced and walked as what it gives (#1747)") {
    const std::string_view when{GENERATE("go", "comptime go")};
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"let l = list(); return l[0] * 10 + l[2];", 13},
        {"let mut l = list(); l[1] = 7; return l[1] + l.xs[1];", 14},
        {"let mut l = list(); l[1] += 5; l[1] *= 2; return l.xs[1];", 14},
        {"let mut l = list(); l[0] = l[2]; return l[0];", 3},
        {"let mut l = list(); l[0] += l[1]; return l[0];", 3},
        {"let l = list(); let r = &l[1]; return *r;", 2},
        {"let mut l = list(); let r = &mut l[1]; r = 9; return l[1];", 9},
        {"let l = list(); let s = l[1..]; return @intCast(i32, s.len) * 10 + s[1];", 23},
        {"let l = list(); return l[0..2][1] + l[..][2];", 5},
        {"let mut l = list(); let s = l[..]; s[0] = 8; return l[0];", 8},
        {"let sum = fn(l: List): i32 { let mut s: i32 = 0; s = l[0] + l[1]; for (l) |x| { s += x; "
         "} return s; }; return sum(list());",
         9},
        {"let l = list(); let mut n: i32 = 0; for (l) |x| { n = n * 10 + x; } return n;", 123},
        {"let l = list(); let mut n: i32 = 0; for (l, 1..) |x, i| { n += x * @intCast(i32, i); } "
         "return n;",
         14},
        {"let mut l = list(); for (l) |&mut x| { x += 1; } return l[0] + l[1] + l[2];", 9},
        {"let mut n: i32 = 0; for (list()) |x| { n += x; } return n;", 6},
        {"return list()[2];", 3},
        {"let l = list(); let r = &l; let mut n = r[0]; for (r) |x| { n += x; } return n + "
         "r[1..][0];",
         9},
        {"let mut l = list(); let r = &mut l; r[0] = 5; for (r) |&mut x| { x += 1; } return l[0];",
         6},
        {"let mut ls = [_]List{ list(), list() }; ls[1][2] = 6; return ls[0][2] * 10 + ls[1][2];",
         36},
        {"let mut l = list(); l[..2] = .{ 4, 5 }; return l[0] * 10 + l[1];", 45},
    }))};
    CAPTURE(body, when);
    CHECK(run(fmt::format(
              "const go = fn(): i32 {{ {} }}; pub const main = fn(): i32 {{ return {}(); }};",
              body,
              when)) == wanted);
}

TEST_CASE(
    "`view` runs once for an index, a slice and a whole loop, after what gives the container") {
    CHECK(run(R"(
        pub const main = fn(): i32 {
            let mut l = list();
            _ = l[0];
            let one = views;
            l[1] += 2;
            let two = views;
            _ = l[0..2];
            for (l) |x| { _ = x; }
            return one * 100 + two * 10 + views;
        };
    )") == 124);
    // An index that changes the container is done before the container is viewed
    CHECK(run(R"(
        let mut order: i32 = 0;
        const from = fn(l: &List): &List { order = order * 10 + 1 + views; return l; };
        const at = fn(): usize { order = order * 10 + 2 + views; return 1; };
        pub const main = fn(): i32 {
            let l = list();
            _ = from(&l)[at()];
            _ = &from(&l)[0..at()];
            return order - 1200 + views * 100;
        };
    )") == 23 + 200);
}

TEST_CASE("Writing through an index needs a value that may be written") {
    const std::string_view body{GENERATE("let l = list(); l[0] = 1;",
                                         "let l = list(); l[0] += 1;",
                                         "let l = list(); let r = &l; r[0] = 1;",
                                         "let l = list(); l[..][0] = 1;")};
    CAPTURE(body);
    CHECK(raises(fmt::format("pub const main = fn(): i32 {{ {} return 0; }};", body),
                 sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("An index past the end is caught as one past a slice's is") {
    CHECK(raises("const go = fn(): i32 { let l = list(); return l[3]; }; const X = go();"
                 "pub const main = fn(): i32 { return X; };",
                 sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A constant and a global are indexed as a local is") {
    CHECK(run(R"(
        const KNOWN = list();
        const THIRD = KNOWN[2] + KNOWN[..][0];
        let mut global = list();
        pub const main = fn(): i32 {
            global[0] = KNOWN[1] + 3;
            let mut n: i32 = 0;
            for (global) |x| { n += x; }
            unroll for (KNOWN) |x| { n += x; }
            return n * 10 + THIRD;
        };
    )") == 164);
    CHECK(raises("pub const main = fn(): i32 { let mut l = list(); l[0] = 2; unroll for (l) |x| { "
                 "_ = x; } return 0; };",
                 sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));
}

TEST_CASE("An index works wherever the value it is of can be named") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"let mut l = list(); let add = fn(): void |&mut l| { l[0] += 4; }; add(); return l[0];",
         5},
        {"let mut l = list(); let p = ^mut l; (*p)[1] = 5; return (*p)[1];", 5},
        {"let o: builtin.Option(List) = .some(list()); if (o) |&l| { return l[1]; } return 0;", 2},
        {"let mut t: struct { a: List, b: List } = .{ .a = list(), .b = list() };"
         "t.a[0] = t.b[2]; for (t.b) |&mut x| { x += 1; } return t.a[0] * 10 + t.b[0];",
         32},
        {"let l = list(); if (l[0] == 1 and l[1] > 1) return l[@intCast(usize, l[0])]; return 0;",
         2},
        {"let g = gen fn(l: List): i32 { for (l) |x| { yield x; } yield l[2] * 10; };"
         "let mut n: i32 = 0; for (g(list())) |x| { n += x; } return n;",
         36},
    }))};
    CAPTURE(body);
    CHECK(run(fmt::format("pub const main = fn(): i32 {{ {} }};", body)) == wanted);
}

TEST_CASE("A generic bounded by `Indexable` indexes, slices and walks what it is given") {
    CHECK(run(R"(
        const total = fn(comptime T: type, items: &T): i32 where T: builtin.Indexable(Item = i32) {
            let mut n: i32 = items[0] * 100;
            for (items) |x| { n += x; }
            return n + items[1..][0] * 1000;
        };
        const bump = fn(comptime T: type, items: &mut T): void where T: builtin.Indexable(Item = i32) {
            items[0] = 7;
            for (items) |&mut x| { x += 1; }
        };
        pub const main = fn(): i32 {
            let mut l = list();
            bump(List, &mut l);
            return l[0] * 10 + total(List, &list()) - 2106;
        };
    )") == 80);
}

TEST_CASE("A type that is an iterator too is walked as one, and indexed all the same") {
    CHECK(run(R"(
        const Both = struct { l: List, at: usize = 2 };
        impl builtin.Indexable for Both {
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 { return self.l.xs[..]; };
        }
        impl builtin.Iterator for Both {
            const Item = i32;
            pub const next = fn(&mut self): builtin.Option(i32) {
                if (self.at == 0) return .none;
                self.at -= 1;
                return .some(50);
            };
        }
        pub const main = fn(): i32 {
            let mut b: Both = .{ .l = list() };
            let mut n = b[1];
            for (&mut b) |x| { n += x; }
            return n;
        };
    )") == 102);
}

TEST_CASE("An item that is move-only stays in what holds it") {
    constexpr std::string_view held{R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const Pair = struct { a: [2]Held };
        impl builtin.Indexable for Pair {
            const Item = Held;
            pub const view = fn(&mut? self): []mut? Held { return self.a[..]; };
        }
        const pair = fn(): Pair { return .{ .a = .{ .{ .v = 1 }, .{ .v = 2 } } }; };
    )"};
    CHECK(run(std::string{held} + R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            {
                let p = pair();
                for (p) |&x| { n += x.v; }
                let mut q = pair();
                q[0].v = 1;
                let r = &mut q;
                for (q) |&mut x| { x.v += 1; }
                for (r) |&mut x| { x.v -= 1; }
                n = n * 10 + p[1].v;
            }
            return n * 2 + dropped;
        };
    )") == (32 * 2) + 6);
    const std::string_view taken{GENERATE("for (p) |x| { _ = x.v; }", "let x = p[0]; _ = &x;")};
    CAPTURE(taken);
    CHECK_FALSE(
        helpers::type_check_diags(
            fmt::format("{}{}pub const main = fn(): i32 {{ let p = pair(); {} return 0; }};",
                        LISTS,
                        held,
                        taken))
            .codes.empty());
}

TEST_CASE("A move-only container is walked where it is, by value of its items or not") {
    CHECK(run(R"(
        @[move_only] const Own = struct { l: List };
        impl builtin.Indexable for Own {
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 { return self.l.xs[..]; };
        }
        const own = fn(): Own { return .{ .l = list() }; };
        const Holds = struct { o: Own };
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            let mut a = own();
            a[0] = 2;
            for (a, a, 0..) |x, y, _| { n += x * y; }
            let b = own();
            for (b) |x| { n += x; }
            for (own()) |x| { n += x; }
            let mut h: Holds = .{ .o = own() };
            h.o[1] = 4;
            for (h.o) |x| { n += x; }
            let p = ^mut a;
            for (*p) |x| { n += x; }
            return n;
        };
    )") == 17 + 6 + 6 + 8 + 7);
    const std::string_view unset{
        GENERATE("let mut l: List = undefined; for (l) |&mut x| { x = 1; }",
                 "let l: List = undefined; for (l) |x| { _ = x; }",
                 "let l: List = undefined; for (l) |&x| { _ = x; }")};
    CAPTURE(unset);
    CHECK(raises(fmt::format("pub const main = fn(): i32 {{ {} return 0; }};", unset),
                 sema::error::READ_OF_UNDEFINED));
}

TEST_CASE("What an index gives borrows the value it is of") {
    const std::string_view kept{GENERATE("h = .{ .p = &l[0], .s = first[..] };",
                                         "h = .{ .p = &first[0], .s = l[..] };",
                                         "h = .{ .p = &first[0], .s = l[1..] };",
                                         "h = .{ .p = &l[..][1], .s = first[..] };",
                                         "for (l) |&x| { h = .{ .p = x, .s = first[..] }; }")};
    CAPTURE(kept);
    const auto program{[&](std::string_view use) {
        return fmt::format(R"(
            const Kept = struct<'r> {{ p: &'r i32, s: []'r i32 }};
            pub const main = fn(): i32 {{
                let first = list();
                let mut h: Kept = .{{ .p = &first[0], .s = first[..] }};
                {{ let mut l = list(); l[0] = 4; {} _ = h.p + h.s[0]; }}
                {}
                return 0;
            }};
        )",
                           kept,
                           use);
    }};
    CHECK(run(program("")) == 0);
    CHECK(raises(program("return h.p + h.s[0];"), sema::error::BORROW_OUTLIVED));
    CHECK(run(R"(
        const last = fn(l: &List): &i32 { return &l[2]; };
        pub const main = fn(): i32 { let l = list(); return *last(&l); };
    )") == 3);
}

TEST_CASE("A type with no `view` says how to index it") {
    const std::string_view use{GENERATE("s[0]", "s[0..1]")};
    const auto             found{helpers::type_check_diags(
        fmt::format("const S = struct {{ v: i32 }}; pub const main = fn(): i32 {{ let s: S = .{{ "
                    ".v = 1 }}; _ = {}; return 0; }};",
                    use))};
    CHECK(found.has_code(sema::error::TYPE_MISMATCH));
    CHECK(found.message_contains("builtin.Indexable"));
}

TEST_CASE("An index ends what its `view` may move, as calling the `view` does") {
    const auto [use, ends]{GENERATE(table<std::string_view, bool>({
        {"_ = x.view();", true},
        {"_ = x[0];", true},
        {"x[0] = 1;", true},
        {"_ = x[0..1];", true},
        {"for (x) |_| {}", true},
        {"_ = x.peek();", false},
    }))};
    CAPTURE(use);
    const auto program{fmt::format(R"(
        const Buf = struct {{
            p: ^mut i32,
            @[invalidates] pub const grow = fn(&mut self): void {{ _ = self; }};
            pub const items = fn(&mut? self): []mut? i32 {{ return @sliceFromPtr(self.p, 2); }};
        }};
        const X = struct<'r> {{
            owner: &'r mut Buf,
            pub const peek = fn(&self): []i32 {{ return self.owner.items(); }};
        }};
        impl<'r> builtin.Indexable for X<'r> {{
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 {{
                self.owner.grow();
                return self.owner.items();
            }};
        }}
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            let mut buf: Buf = .{{ .p = ^mut xs[0] }};
            let mut x: X = .{{ .owner = &mut buf }};
            let kept = &buf.items()[0];
            {}
            return kept;
        }};
    )",
                                   use)};
    CHECK(helpers::raised(program, sema::error::BORROW_OUTLIVED) == ends);
}

TEST_CASE("The `view` of a slice that only reads does too, however it is called") {
    const std::string_view call{GENERATE("read.view()", "Read.view(&mut read)", "read[..]")};
    CAPTURE(call);
    const auto program{[&](std::string_view type) {
        return fmt::format(R"(
            pub const main = fn(): i32 {{
                const Read = {};
                let mut array = [_]i32{{ 1, 2 }};
                let mut read: Read = array[..];
                _ = &mut read;
                let write = {};
                write[0] = 5;
                return array[0];
            }};
        )",
                           type,
                           call);
    }};
    CHECK(helpers::raised(program("[]i32"), sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::compile_and_run(program("[]mut i32")) == 5);
}

TEST_CASE("A field behind a `&mut` is walked as writable as it is") {
    CHECK(run(R"(
        const Node = struct {
            kids: List,
            const bump = fn(&mut self): void { for (self.kids) |&mut k| { k += 1; } };
            const sum = fn(&self): i32 { let mut n: i32 = 0; for (self.kids) |&k| { n += k; } return n; };
        };
        const each = fn(n: &mut Node): void { for (n.kids) |&mut k| { k *= 2; } };
        pub const main = fn(): i32 {
            let mut n: Node = .{ .kids = list() };
            n.bump();
            each(&mut n);
            return n.sum();
        };
    )") == 18);
    CHECK(raises(
        "const Node = struct { kids: List, const bump = fn(&self): void { for (self.kids) |&mut k| "
        "{ k "
        "+= 1; } }; }; pub const main = fn(): i32 { let n: Node = .{ .kids = list() }; n.bump(); "
        "return 0; };",
        sema::error::ASSIGNMENT_TO_CONST));
}

} // namespace ghoti::tests
