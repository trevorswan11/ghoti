#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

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

constexpr std::string_view BIG{R"(
    const Big = struct { a: [16]i32, n: i32 };
    const make = fn(n: i32): Big { return .{ .a = undefined, .n = n }; };
    const peek = fn(b: &Big): i32 { return b.n; };
)"};

} // namespace

TEST_CASE("a value passed for a `&T` parameter is borrowed") {
    check_both(fmt::format(R"({}
        const t = fn(): i32 {{
            let b = make(10);
            let mut m = make(20);
            let xs = [_]Big{{ make(1), make(2) }};
            // A binding, a `let mut`, an element, a temporary, and the written `&b` all agree
            return peek(b) + peek(m) + peek(xs[1]) + peek(make(5)) + peek(&b);
        }};
    )",
                           BIG),
               47);
}

TEST_CASE("an untyped value passed for a `&T` becomes a `T` for the call") {
    check_both(R"(
        const P = struct { x: i32, y: i32 };
        const Tag = enum { a, b };
        const sum = fn(p: &P): i32 { return p.x + p.y; };
        const deref = fn(n: &i32): i32 { return *n; };
        const is_b = fn(tag: &Tag): bool { return *tag == .b; };
        const first = fn(xs: &[3]i32): i32 { return xs[0]; };
        const t = fn(): i32 {
            return sum(.{ .x = 3, .y = 4 }) + deref(30) + first(.{ 2, 0, 0 }) +
                @intFromBool(i32, is_b(.b));
        };
    )",
               40);
}

TEST_CASE("a borrowed argument is the caller's storage, not a copy") {
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const address = fn(b: &Big): usize {{ return @intFromPtr(^b.n); }};
        pub const main = fn(): i32 {{
            let mut m = make(1);
            let xs = [_]Big{{ make(1), make(2) }};
            let same = address(m) == @intFromPtr(^m.n) and address(xs[1]) == @intFromPtr(^xs[1].n);
            return if (same) 1 else 0;
        }};
    )",
                                               BIG)) == 1);
}

TEST_CASE("generic, method, closure and function-value calls borrow too") {
    check_both(R"(
        const Counter = struct { n: i32 };
        impl Counter {
            pub const add = fn(&self, other: &Counter): i32 { return self.n + other.n; };
        }
        const get = fn(comptime T: type, v: &T): T { return *v; };
        const twice = fn(n: &i32): i32 { return *n * 2; };
        const t = fn(): i32 {
            let c: Counter = .{ .n = 2 };
            let x: i32 = 5;
            let f = twice;
            let g = fn(n: &i32): i32 { return *n + 1; };
            return c.add(c) + Counter.add(c, .{ .n = 1 }) + get(i32, x) + get(i32, 7) + f(x) +
                g(x);
        };
    )",
               35);
}

TEST_CASE("a `&mut T` parameter still takes only a written `&mut`") {
    expect_error(R"(
        const bump = fn(n: &mut i32): void { *n += 1; };
        pub const main = fn(): i32 {
            let mut x: i32 = 1;
            bump(x);
            return x;
        };
    )",
                 sema::error::TYPE_MISMATCH);
}

TEST_CASE("an array passed for a `&[]T` lends its slice") {
    check_both(R"(
        const len = fn(s: &[]u8): usize { return s.len; };
        const sum = fn(xs: &[]i32): i32 {
            let mut total: i32 = 0;
            for (*xs) |x| { total += x; }
            return total;
        };
        const t = fn(): i32 {
            const xs = [_]i32{ 1, 2, 3 };
            const empty: builtin.Option([]u8) = .none;
            const n = len("abcde") + empty.unwrap_or("what").len;
            return @as(i32, @intCast(n)) + sum(xs[..]);
        };
    )",
               15);
}

TEST_CASE("a value of another type isn't borrowed for a `&T`") {
    expect_error(R"(
        const P = struct { x: i32 };
        const peek = fn(p: &P): i32 { return p.x; };
        pub const main = fn(): i32 { return peek(@as(i32, 3)) + peek(4); };
    )",
                 sema::error::TYPE_MISMATCH);
}

TEST_CASE("a large by-value parameter is the callee's own copy, even when it borrows it") {
    CHECK(helpers::compile_and_run(R"(
        const H = struct { xs: [40]i64, tag: i64 };
        const make = fn(t: i64): H {
            let mut h: H = .{ .xs = undefined, .tag = 0 };
            for (0uz..40) |i| { h.xs[i] = @intCast(i64, i); }
            h.tag = t;
            return h;
        };
        const peek = fn(h: &H): i64 { return h.xs[39] + h.tag; };
        @[inline(.never)] const scribble = fn(h: H, small: u8): i64 {
            h.tag = 1000;
            h.xs[0] = 7;
            return peek(h) + @as(i64, small) + h.xs[0];
        };
        @[inline(.never)] const twice = fn(h: H): i64 {
            let mut local = h;
            local.tag = 5;
            return peek(h) + peek(h) + local.tag + h.tag;
        };
        pub const main = fn(): i32 {
            let h = make(3);
            let ok = scribble(h, 200) == 1246 and twice(h) == 92 and h.tag == 3 and h.xs[0] == 0;
            return if (ok) 1 else 0;
        };
    )") == 1);
}

TEST_CASE("an argument behind an under-aligned pointer is borrowed as an aligned copy") {
    CHECK(helpers::compile_and_run(R"(
        const get = fn(r: &u32): u32 { return *r; };
        const at = fn(r: &u32): usize { return @intFromPtr(^r); };
        pub const main = fn(): i32 {
            let mut bytes: [8]u8 = .{ 0, 7, 0, 0, 0, 0, 0, 0 };
            let p: ^align(1) u32 = @ptrCast(^align(1) u32, ^bytes[1]);
            let s: []align(1) u32 = p[0..1];
            let aligned = at(*p) % 4 == 0 and at(s[0]) % 4 == 0;
            return if (aligned and get(*p) == 7 and get(s[0]) == 7) 1 else 0;
        };
    )") == 1);
}

TEST_CASE("a value passed for a `&auto` parameter is borrowed as a `&T` of its type") {
    check_both(R"(
        const P = struct { x: i64, pad: [8]i64 };
        const size = fn(v: &auto): i32 { return @intCast(i32, @sizeOf(@TypeOf(*v))); };
        const head = fn(xs: &[]auto): i64 { return @as(i64, xs[0]); };
        const t = fn(): i32 {
            let p: P = .{ .x = 1, .pad = @splat(0) };
            let n: u16 = 3;
            let arr = [_]i32{ 7, 8 };
            let s: []i32 = arr[0..];
            return size(p) + size(n) + size(&p) + @intCast(i32, head(s));
        };
    )",
               72 + 2 + 72 + 7);
}

TEST_CASE("comparing large structs, arrays and options passes each side by reference") {
    check_both(R"(
        const V = struct { a: i32, pad: [16]i64 };
        impl builtin.PartialEquatable for V {}
        impl builtin.Equatable for V {}
        impl builtin.PartialComparable for V {}
        impl builtin.Comparable for V {}
        const v = fn(a: i32): V { return .{ .a = a, .pad = @splat(0) }; };
        const t = fn(): i32 {
            let a = v(1);
            let b = v(2);
            let r: &V = &a;
            let xs = [_]V{ v(1), v(2) };
            let o: builtin.Option(V) = .some(v(1));
            let ok = a != b and a < b and r == a and xs[0] == a and xs[1] > xs[0] and
                a == .{ .a = 1, .pad = @splat(0) } and o == .some(a) and a.max(b).a == 2;
            return if (ok) 1 else 0;
        };
    )",
               1);
}

TEST_CASE("A method call reads through pointers to its receiver, by value too (#1052)") {
    check_both(R"(
        const I = interface { pub const twice = fn(self): i32; };
        const C = struct {
            n: i32,
            pub const get = fn(&self): i32 { return self.n; };
            pub const val = fn(self): i32 { return self.n; };
            pub const bump = fn(&mut self): void { self.n += 1; };
        };
        impl I for C { pub const twice = fn(self): i32 { return self.n * 2; }; }
        const t = fn(): i32 {
            let mut c = C{ .n = 5 };
            let mut p: ^mut C = ^mut c;
            p.bump();
            let pp: ^mut ^mut C = ^mut p;
            pp.bump();
            let q: ^C = ^c;
            let qq: ^^C = ^q;
            return p.val() + q.twice() + pp.get() + qq.val() + qq.twice();
        };
    )",
               7 + 14 + 7 + 7 + 14);
}

} // namespace ghoti::tests
