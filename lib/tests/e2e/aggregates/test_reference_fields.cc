#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A struct can store a &i32 field and read through it") {
    CHECK(helpers::compile_and_run(R"(
        const RefHolder = struct<'r> { r: &'r i32 };
        pub const main = fn(): i32 {
            let mut x: i32 = 41;
            let h = RefHolder{ .r = &x };
            return h.r + 1;
        };
    )") == 42);
}

TEST_CASE("A struct &mut i32 field writes through to the referent") {
    CHECK(helpers::compile_and_run(R"(
        const MutHolder = struct<'r> { r: &'r mut i32 };
        pub const main = fn(): i32 {
            let mut x: i32 = 5;
            let h = MutHolder{ .r = &mut x };
            *h.r = 99;
            return x;
        };
    )") == 99);
}

TEST_CASE("A reference struct field aliases the live value after it changes") {
    CHECK(helpers::compile_and_run(R"(
        const RefHolder = struct<'r> { r: &'r mut i32 };
        pub const main = fn(): i32 {
            let mut x: i32 = 1;
            let h = RefHolder{ .r = &mut x };
            x = 41;
            return h.r + 1;
        };
    )") == 42);
}

TEST_CASE("A nested struct reference field reads through two hops") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct<'r> { r: &'r i32 };
        const Outer = struct<'r> { inner: Inner<'r> };
        pub const main = fn(): i32 {
            let mut x: i32 = 41;
            let o = Outer{ .inner = Inner{ .r = &x } };
            return o.inner.r + 1;
        };
    )") == 42);
}

TEST_CASE("A struct with a &mut field is passed by value and mutates its referent") {
    CHECK(helpers::compile_and_run(R"(
        const Sink = struct<'r> { out: &'r mut i32 };
        const bump = fn(s: Sink): void {
            *s.out = *s.out + 1;
        };
        pub const main = fn(): i32 {
            let mut x: i32 = 41;
            let s = Sink{ .out = &mut x };
            bump(s);
            return x;
        };
    )") == 42);
}

TEST_CASE("A function returns a struct carrying a reference into a caller-owned value") {
    CHECK(helpers::compile_and_run(R"(
        const Ref = struct<'r> { r: &'r i32 };
        const wrap = fn(v: &i32): Ref {
            return Ref{ .r = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = 41;
            let w = wrap(&x);
            return w.r + 1;
        };
    )") == 42);
}

TEST_CASE("An extern struct or union may still hold a raw pointer field") {
    helpers::expect_accepted(R"(
        const CView = extern struct { data: ^u8, len: usize };
        const CPayload = extern union { as_ptr: ^u8, as_int: usize };
        const f = fn(v: CView, p: CPayload): usize {
            return v.len + p.as_int;
        };
    )");
}

TEST_CASE("A reference to what is known at compile time outlives the function that makes it") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const literal = fn(): &'static i32 { return &1; };
        const scalar = fn(): &'static i32 { const K: i32 = 6; return &K; };
        const whole = fn(): &'static P { const Q: P = .{ .a = 3, .b = 4 }; return &Q; };
        const field = fn(): &'static i32 { const Q: P = .{ .a = 3, .b = 5 }; return &Q.b; };
        const captured = fn(): i32 {
            const L: i32 = 7;
            let give = fn(): &'static i32 { return &L; };
            let r = give();
            _ = busy(3);
            return *r;
        };
        const busy = fn(n: i32): i32 { let mut xs: [16]i32 = @splat(n); xs[3] += 1; return xs[3]; };
        pub const main = fn(): i32 {
            let a = literal();
            let b = scalar();
            let c = whole();
            let d = field();
            _ = busy(9);
            return *a + *b * 2 + c.b * 3 + *d * 4 + captured();
        };
    )") == 1 + 12 + 12 + 20 + 7);
}

TEST_CASE("Every address of a `let` is of the one place it has") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let x: i32 = 5;
            let p = ^x;
            let r = &x;
            return if (p == ^x and p == ^r) 1 else 0;
        };
    )") == 1);
}

} // namespace ghoti::tests
