#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A type in a function names a runtime local's type through `@TypeOf`") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            let c = p;
            const S = struct { f: @TypeOf(c) };
            let s = S{ .f = c };
            return s.f;
        };
        pub const main = fn(): i32 { return f(3); };
    )") == 3);
}

TEST_CASE("A field typed by a runtime closure holds the closure") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const mk = fn(p: P): i32 {
            let c = fn(x: i32): i32 { return x + p.a * p.b; };
            const S = struct { f: @TypeOf(c) };
            let s = S{ .f = c };
            return s.f(1);
        };
        const k = mk(.{ .a = 2, .b = 3 });
        pub const main = fn(): i32 { return k + mk(.{ .a = 1, .b = 1 }); };
    )") == 7 + 2);
}

TEST_CASE("A method's signature names a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            const S = struct {
                f: @TypeOf(p),
                const g = fn(x: @TypeOf(p)): @TypeOf(p) { return x + 1; };
            };
            let s = S{ .f = p };
            return S.g(s.f);
        };
        const k = f(1);
        pub const main = fn(): i32 { return f(3) + k; };
    )") == 4 + 2);
}

TEST_CASE("A member constant reads a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): usize {
            const S = struct { const n = @sizeOf(@TypeOf(p)); };
            return S.n;
        };
        pub const main = fn(): i32 { return @intCast(f(3)); };
    )") == 4);
}

TEST_CASE("A nested type names a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: u8): u8 {
            const Outer = struct {
                i: Inner,
                const Inner = struct { v: @TypeOf(p) };
            };
            const o = Outer{ .i = .{ .v = p } };
            return o.i.v;
        };
        pub const main = fn(): i32 { return f(7); };
    )") == 7);
}

TEST_CASE("Types sharing a runtime local's type are each their own") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            let a = p;
            let b = p + 1;
            const S = struct { x: @TypeOf(a), y: @TypeOf(b) };
            const T = struct { x: @TypeOf(a), y: @TypeOf(b) };
            let s = S{ .x = a, .y = b };
            let t: T = .{ .x = s.x, .y = s.y };
            return t.x + t.y;
        };
        pub const main = fn(): i32 { return f(3); };
    )") == 7);
}

TEST_CASE("An enum's backing type and a union's tag name a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: u8): u8 {
            const E = enum : @TypeOf(p) { a = 1, b = 2 };
            const U = union(E) { a: @TypeOf(p), b: bool };
            const u = U{ .a = p };
            return @backingInt(E.b) + u.a;
        };
        const k = f(1);
        pub const main = fn(): i32 { return f(7) + k; };
    )") == 9 + 3);
}

TEST_CASE("An enum's backing type isn't shadowed by its own variants") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = u8;
        const E = enum : Tag { Tag = 3, b = 4 };
        const U = union(E) { Tag: bool, b: i32, const E = bool; };
        pub const main = fn(): i32 {
            const u = U{ .b = 5 };
            return @backingInt(E.Tag) + u.b;
        };
    )") == 8);
}

TEST_CASE("A type that reads a runtime local's value is still rejected") {
    CHECK(helpers::raised(R"(
        const f = fn(p: i32): i32 {
            const S = struct {
                f: @TypeOf(p),
                const g = fn(): i32 { return p; };
            };
            return S.g();
        };
        pub const main = fn(): i32 { return f(3); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

} // namespace ghoti::tests
