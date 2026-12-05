#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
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

TEST_CASE("a value of another type isn't borrowed for a `&T`") {
    expect_error(R"(
        const P = struct { x: i32 };
        const peek = fn(p: &P): i32 { return p.x; };
        pub const main = fn(): i32 { return peek(@as(i32, 3)) + peek(4); };
    )",
                 sema::error::TYPE_MISMATCH);
}

} // namespace ghoti::tests
