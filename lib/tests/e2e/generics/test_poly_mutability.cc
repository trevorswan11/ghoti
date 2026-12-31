#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// Runs `t()` both at runtime and folded through `comptime t()`; each must give `expected`
auto check_both(std::string_view defs, u32 expected) -> void {
    const auto runtime{fmt::format("{}\npub const main = fn(): i32 {{ return t(); }};", defs)};
    const auto folded{
        fmt::format("{}\npub const main = fn(): i32 {{ return comptime t(); }};", defs)};
    CHECK(helpers::compile_and_run(runtime) == expected);
    CHECK(helpers::compile_and_run(folded) == expected);
}

auto expect_error(std::string_view source, sema::error code) -> void {
    const auto [ctx, idx]{helpers::expect_compile_error(source)};
    const auto& diags{ctx->root_mod.diagnostics.as<sema::diagnostics>()};
    CHECK(std::ranges::any_of(diags, [&](const auto& diag) { return diag.get_error() == code; }));
}

constexpr std::string_view VEC{R"(
    const Vec = struct {
        items: [3]i32,
        pub const at = fn(&mut? self, i: usize): &mut? i32 { return &mut? self.items[i]; };
        pub const first = fn(&mut? self): ^mut? i32 { return ^mut? self.items[0]; };
        // A `mut?` call inside a `mut?` function passes its own mutability along
        pub const last = fn(&mut? self): &mut? i32 { return self.at(2); };
    };
)"};

} // namespace

TEST_CASE("a `mut?` accessor is mutable through a `let mut` receiver") {
    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let mut v: Vec = .{{ .items = .{{1, 2, 3}} }};
            let r = v.at(1);
            r = 20;
            let p = v.first();
            *p += 10;
            let l = v.last();
            l = 30;
            return v.items[0] + v.items[1] + v.items[2];
        }};
    )",
                           VEC),
               61);
}

TEST_CASE("a `mut?` accessor reads through a `let` receiver") {
    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let v: Vec = .{{ .items = .{{4, 5, 6}} }};
            return v.at(2) + v.last() + *v.first();
        }};
    )",
                           VEC),
               16);
}

TEST_CASE("a `mut?` slice parameter follows its argument") {
    check_both(R"(
        const get = fn(s: []mut? i32, i: usize): &mut? i32 { return &mut? s[i]; };
        const t = fn(): i32 {
            let mut a = [_]i32{7, 8, 9};
            let e = get(a[..], 2);
            e = 90;
            let b = [_]i32{1, 2};
            return a[2] + get(b[..], 1);
        };
    )",
               92);
}

TEST_CASE("a `match` capture by `&mut?` reborrows the payload") {
    check_both(R"(
        const U = union(enum) { a: i32, b: void };
        const payload = fn(u: &mut? U): &mut? i32 {
            return match (u) { .a(|&mut? v|) => v, .b => unreachable };
        };
        const t = fn(): i32 {
            let mut u: U = .{ .a = 1 };
            let p = payload(&mut u);
            p = 41;
            return match (u) { .a(|v|) => v + 1, .b => 0 };
        };
    )",
               42);
}

TEST_CASE("writing through a `mut?` view is an error") {
    expect_error("const f = fn(x: &mut? i32): void { x = 5; };", sema::error::ASSIGNMENT_TO_CONST);
    expect_error("const f = fn(s: []mut? i32): void { s[0] = 1; };",
                 sema::error::ASSIGNMENT_TO_CONST);
}

TEST_CASE("`&mut?` of a place not reached through a `mut?` parameter is an error") {
    expect_error(R"(
        const f = fn(x: &mut? i32): &mut? i32 { let mut y: i32 = 1; return &mut? y; };
    )",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
    expect_error(R"(
        const f = fn(s: []i32): void { for (s) |&mut? e| { _ = e; } };
    )",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
}

TEST_CASE("a `mut?` view only takes its mutability from a `mut?` parameter") {
    // A mutable or constant view can't become a `mut?` one
    expect_error(R"(
        const f = fn(x: &mut? i32): &mut? i32 { let mut y: i32 = 1; return &mut y; };
    )",
                 sema::error::RETURN_TYPE_MISMATCH);
    expect_error("const f = fn(x: &i32): &mut? i32 { return x; };",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
    expect_error("const S = struct { r: &mut? i32 };", sema::error::ILLEGAL_POLY_MUTABILITY);
    expect_error("const U = union(enum) { a: []mut? u8, b: void };",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
    expect_error("let g: ^mut? i32 = undefined;", sema::error::ILLEGAL_POLY_MUTABILITY);
}

TEST_CASE("an interface's `mut?` method needs a `mut?` impl and can't be called through `dyn`") {
    constexpr std::string_view iface{R"(
        const I = interface { pub const get = fn(&mut? self): &mut? i32; };
        const S = struct { v: i32 };
    )"};
    expect_error(fmt::format(R"({}
        impl I for S {{ pub const get = fn(&mut self): &mut i32 {{ return &mut self.v; }}; }}
    )",
                             iface),
                 sema::error::IMPL_SELF_MISMATCH);
    expect_error(fmt::format(R"({}
        impl I for S {{ pub const get = fn(&mut? self): &mut? i32 {{ return &mut? self.v; }}; }}
        const use = fn(x: &dyn I): i32 {{ return x.get(); }};
    )",
                             iface),
                 sema::error::ILLEGAL_POLY_MUTABILITY);
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        impl I for S {{ pub const get = fn(&mut? self): &mut? i32 {{ return &mut? self.v; }}; }}
        pub const main = fn(): i32 {{
            let mut s: S = .{{ .v = 3 }};
            let r = s.get();
            r = 9;
            return s.v;
        }};
    )",
                                               iface)) == 9);
}

TEST_CASE("a generic function's `mut?` result takes the call's mutability") {
    check_both(R"(
        const first = fn(comptime T: type, s: []mut? T): &mut? T { return &mut? s[0]; };
        const t = fn(): i32 { let mut a = [2]i32{ 1, 1 }; first(i32, a[0..]) = 2; return a[0]; };
    )",
               2);
}

TEST_CASE("a `mut?` view inside a ctor instance's arguments takes the call's mutability") {
    constexpr std::string_view BOXED{R"(
        const Box = fn(comptime T: type): type { return struct { pub r: T }; };
        const Vec = struct {
            items: [3]i32,
            pub const at = fn(&mut? self, i: usize): Box(&mut? i32) { return .{ .r = &mut? self.items[i] }; };
            pub const nested = fn(&mut? self): Box(Box(&mut? i32)) { return .{ .r = self.at(0) }; };
            pub const opt = fn(&mut? self): builtin.Option(&mut? i32) { return .some(&mut? self.items[2]); };
        };
        const head = fn(s: []mut? i32): Box([]mut? i32) { return .{ .r = s[0..1] }; };
    )"};

    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let mut v: Vec = .{{ .items = .{{1, 2, 3}} }};
            v.at(1).r = 20;
            v.nested().r.r = 10;
            v.opt()! = 30;
            let mut a = [_]i32{{4, 5}};
            head(a[..]).r[0] = 40;
            return v.items[0] + v.items[1] + v.items[2] + a[0];
        }};
    )",
                           BOXED),
               100);

    // A constant receiver or argument still reads through the instance
    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let v: Vec = .{{ .items = .{{1, 2, 3}} }};
            const a = [_]i32{{4, 5}};
            return v.at(1).r + v.nested().r.r + v.opt()! + head(a[..]).r[0];
        }};
    )",
                           BOXED),
               10);

    expect_error(fmt::format(R"({}
        pub const main = fn(): i32 {{
            let v: Vec = .{{ .items = .{{1, 2, 3}} }};
            v.at(1).r = 20;
            return 0;
        }};
    )",
                             BOXED),
                 sema::error::ASSIGNMENT_TO_CONST);
}

TEST_CASE("A tuple in a `mut?` result takes the call's mutability, element by element") {
    constexpr std::string_view PAIR{R"(
        const Pair = struct {
            k: i32,
            v: i32,
            pub const both = fn(&mut? self): struct { &i32, &mut? i32 } {
                return .{ &self.k, &mut? self.v };
            };
            pub const maybe = fn(&mut? self): builtin.Option(struct { &i32, &mut? i32 }) {
                return .some(self.both());
            };
        };
    )"};

    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let mut p: Pair = .{{ .k = 1, .v = 2 }};
            let .{{ |k|, |v| }} = p.both();
            v = 10 + k;
            p.maybe().unwrap().1 += 5;
            let frozen: Pair = p;
            let r = frozen.both();
            return r.0 + r.1;
        }};
    )",
                           PAIR),
               17);

    expect_error(fmt::format(R"({}
        pub const main = fn(): i32 {{
            let p: Pair = .{{ .k = 1, .v = 2 }};
            p.both().1 = 3;
            return 0;
        }};
    )",
                             PAIR),
                 sema::error::ASSIGNMENT_TO_CONST);

    // Held anywhere but a `mut?` function's parameters, result and locals, it's still an error
    expect_error("const S = struct { t: struct { i32, &mut? i32 } };",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
    expect_error("const f = fn(x: &i32): struct { &mut? i32 } { return .{ x }; };",
                 sema::error::ILLEGAL_POLY_MUTABILITY);
}

TEST_CASE("A `mut?` array reference takes its mutability from the argument, like a slice") {
    CHECK(helpers::compile_and_run(R"(
        const first = fn(a: &mut? [2]i32): &mut? i32 { return &mut? a[0]; };
        pub const main = fn(): i32 {
            let mut x: [2]i32 = .{ 1, 2 };
            let r = first(&mut x);
            r = 9;
            const y: [2]i32 = .{ 3, 4 };
            return x[0] + first(&y);
        };
    )") == 12);
}

TEST_CASE("A `mut?` method's wrapped result takes the mutability of a `&` receiver (#1065)") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            pub v: i32,
            pub const maybe = fn(&mut? self): builtin.Option(&mut? i32) {
                return .some(&mut? self.v);
            };
        };
        const read = fn(s: &S): builtin.Option(&i32) { return s.maybe(); };
        const write = fn(s: &mut S): void { *s.maybe().unwrap() = 9; };
        const Table = fn(comptime T: type): type {
            return struct {
                pub items: [2]T,
                pub const last = fn(&mut? self): builtin.Option(&mut? T) {
                    return .some(&mut? self.items[1]);
                };
            };
        };
        const last = fn(t: &Table(i32)): builtin.Option(&i32) { return t.last(); };
        pub const main = fn(): i32 {
            let mut s: S = .{ .v = 3 };
            if (*read(&s).unwrap() != 3) { return 1; }
            write(&mut s);
            let t: Table(i32) = .{ .items = .{ 4, 5 } };
            return s.v + *last(&t).unwrap();
        };
    )") == 14);
}

TEST_CASE("A generic `mut?` method's result takes the receiver's mutability (#1066)") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                pub v: T,
                pub const get = fn(&mut? self, f: impl Fn(x: &T): bool): builtin.Option(&mut? T) {
                    if (!f(&self.v)) { return .none; }
                    return .some(&mut? self.v);
                };
            };
        };
        const yes = fn(_: &i32): bool { return true; };
        const read = fn(b: &Box(i32)): builtin.Option(&i32) { return b.get(yes); };
        pub const main = fn(): i32 {
            let mut b: Box(i32) = .{ .v = 1 };
            *b.get(yes).unwrap() = 2;
            let c: Box(i32) = .{ .v = 5 };
            let r: builtin.Option(&i32) = c.get(yes);
            return b.v + *r.unwrap() + *read(&b).unwrap();
        };
    )") == 9);
    CHECK(helpers::raised(R"(
        const Box = struct {
            pub v: i32,
            pub const get = fn(&mut? self, comptime k: i32): &mut? i32 { return &mut? self.v; };
        };
        pub const main = fn(): void { let b: Box = .{ .v = 1 }; *b.get(0) = 2; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A `mut?` method forwards its mutability to a `mut?` method of a field (#1092)") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct {
            pub x: i32,
            pub const get = fn(&mut? self): &mut? i32 { return &mut? self.x; };
            pub const maybe = fn(&mut? self): builtin.Option(&mut? i32) {
                return .some(&mut? self.x);
            };
        };
        const Outer = struct {
            pub inner: Inner,
            pub pair: [2]Inner,
            pub const get = fn(&mut? self): &mut? i32 { return self.inner.get(); };
            pub const maybe = fn(&mut? self): builtin.Option(&mut? i32) {
                return self.inner.maybe();
            };
            pub const second = fn(&mut? self): &mut? i32 { return self.pair[1].get(); };
        };
        const Wrap = fn(comptime T: type): type {
            return struct {
                pub outer: T,
                pub const get = fn(&mut? self): &mut? i32 { return self.outer.get(); };
            };
        };
        const read = fn(o: &Outer): i32 { return *o.get() + *o.maybe().unwrap(); };
        pub const main = fn(): i32 {
            let mut o: Outer = .{ .inner = .{ .x = 1 }, .pair = .{ .{ .x = 0 }, .{ .x = 0 } } };
            *o.get() = 2;
            *o.maybe().unwrap() += 1;
            *o.second() = 4;
            let mut w: Wrap(Outer) = .{ .outer = o };
            *w.get() = 10;
            let frozen: Outer = o;
            let r: &i32 = frozen.get();
            return read(&o) + o.pair[1].x + w.outer.inner.x + *r;
        };
    )") == 23);
    CHECK(helpers::raised(R"(
        const Inner = struct {
            pub x: i32,
            pub const get = fn(&mut? self): &mut? i32 { return &mut? self.x; };
        };
        const Outer = struct {
            pub inner: Inner,
            pub const get = fn(&mut? self): &mut? i32 { return self.inner.get(); };
        };
        pub const main = fn(): void { let o: Outer = .{ .inner = .{ .x = 1 } }; *o.get() = 2; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("an `Option(&mut? T)` gives its payload back inside a `mut?` function") {
    CHECK(helpers::compile_and_run(R"(
        const T = struct { x: i32 };
        const first = fn(w: &mut? T): &mut? T {
            let o: builtin.Option(&mut? T) = .some(w);
            return o.unwrap();
        };
        pub const main = fn(): i32 {
            let mut t = T{ .x = 1 };
            first(&mut t).x = 4;
            return first(&t).x;
        };
    )") == 4);
    CHECK(helpers::raised(R"(
        const T = struct { x: i32 };
        const first = fn(w: &mut? T): &mut? T {
            let o: builtin.Option(&mut? T) = .some(w);
            return o.unwrap();
        };
        pub const main = fn(): void { let t = T{ .x = 1 }; first(&t).x = 4; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A `mut?` slice may come through a call, a slice or a name at compile time too") {
    const std::string_view body{GENERATE("return self.get()[..];",
                                         "let r = &mut? self.p; return r[..];",
                                         "return self.p[..][0..2];")};
    const std::string_view when{GENERATE("go", "comptime go")};
    CAPTURE(body, when);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const V = struct {{
            p: [2]i32,
            pub const get = fn(&mut? self): &mut? [2]i32 {{ return &mut? self.p; }};
            pub const view = fn(&mut? self): []mut? i32 {{ {} }};
        }};
        const go = fn(): i32 {{
            let mut v: V = .{{ .p = .{{ 1, 2 }} }};
            v.view()[0] = 5;
            let r = &v;
            return v.p[0] + r.view()[1];
        }};
        pub const main = fn(): i32 {{ return {}(); }};
    )",
                                               body,
                                               when)) == 7);
}

} // namespace ghoti::tests
