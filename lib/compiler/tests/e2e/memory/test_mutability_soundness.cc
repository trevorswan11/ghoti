#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view WRITER{R"(
    const Sh = interface { pub const v = fn(&mut self): i32; };
    const A = struct { a: i32 };
    impl Sh for A { pub const v = fn(&mut self): i32 { self.a += 1; return self.a; }; }
)"};

constexpr std::string_view ITERATOR{R"(
    const It = interface { Item: type; pub const next = fn(&self): Item; };
    const C = struct { i: u8 };
    impl It for C { const Item = u8; pub const next = fn(&self): u8 { return 200; }; }
)"};

[[nodiscard]] auto with(std::string_view prelude, std::string_view body) -> std::string {
    return std::string{prelude} + std::string{body};
}

} // namespace

TEST_CASE("An impl may ask for less access than its requirement grants") {
    CHECK(helpers::compile_and_run(R"(
        const Sh = interface { pub const v = fn(&mut self): i32; };
        const A = struct { a: i32 };
        impl Sh for A { pub const v = fn(&self): i32 { return self.a + 1; }; }
        const st = fn(s: &mut impl Sh): i32 { return s.v(); };
        pub const main = fn(): i32 {
            let mut a = A{ .a = 1 };
            let d: &mut dyn Sh = &mut a;
            return d.v() * 10 + st(&mut a) + a.v();
        };
    )") == 24);
}

TEST_CASE("A read-only `dyn` can't call a method that writes through `self`") {
    CHECK(helpers::raised(
        with(WRITER,
             "pub const main = fn(): i32 { let a = A{ .a = 1 }; let d: &dyn Sh = &a; return "
             "d.v(); };"),
        sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(
        with(WRITER,
             "pub const main = fn(): i32 { let a = A{ .a = 1 }; let d: ^dyn Sh = ^a; return "
             "d.v(); };"),
        sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A read-only pointer doesn't become a `dyn` that writes") {
    CHECK(helpers::raised(
        with(WRITER,
             "pub const main = fn(): i32 { let a = A{ .a = 1 }; let m: &mut dyn Sh = &a; return "
             "m.v(); };"),
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(
        with(WRITER,
             "pub const main = fn(): i32 { let a = A{ .a = 1 }; let m: ^mut dyn Sh = ^a; return "
             "m.v(); };"),
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::compile_and_run(with(
              WRITER,
              "pub const main = fn(): i32 { let mut a = A{ .a = 1 }; let m: &mut dyn Sh = &mut a; "
              "_ = m.v(); return a.a; };")) == 2);
}

TEST_CASE("A `dyn` pinning an associated type takes only an impl that binds it") {
    CHECK(helpers::raised(
        with(ITERATOR,
             "pub const main = fn(): i32 { let c = C{ .i = 0 }; let d: &dyn It(Item = [4]u64) = "
             "&c; return @intCast(d.next()[0]); };"),
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::compile_and_run(with(
              ITERATOR,
              "pub const main = fn(): i32 { let c = C{ .i = 0 }; let d: &dyn It(Item = u8) = &c; "
              "return @intCast(d.next() - 190); };")) == 10);
}

TEST_CASE("A `let` annotated with a read-only pointer or reference holds that type") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: i32 = 1;
            let p: ^i32 = ^mut a;
            let r: &i32 = &mut a;
            let o: ^opaque = ^a;
            const ok = @TypeOf(p) == ^i32 and @TypeOf(r) == &i32 and @TypeOf(o) == ^opaque;
            return if (ok) 0 else 1;
        };
    )") == 0);
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { let mut a: i32 = 1; let p: ^i32 = ^mut a; *p = 2; return "
        "a; };",
        sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { let a: i32 = 1; let o: ^opaque = ^a; let q: ^i32 = o; "
        "return *q; };",
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        let mut g: i32 = 1;
        const P: ^i32 = ^mut g;
        pub const main = fn(): i32 { let q: ^mut i32 = P; *q = 3; return g; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("Read-only arrays and strings don't become mutable slices") {
    CHECK(helpers::raised(R"(
        const A = [2]mut i32{ 1, 2 };
        const f = fn(s: []mut i32): void { s[0] = 7; };
        pub const main = fn(): i32 { f(A); return A[0]; };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const f = fn(s: []mut u8): void { s[0] = 120; };
        pub const main = fn(): i32 { f("abc"); return 0; };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const A = [2]mut i32{ 1, 2 };
        pub const main = fn(): i32 { for (A) |&mut x| { x = 9; } return A[0]; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(R"(
        const A = [2]mut i32{ 1, 2 };
        pub const main = fn(): i32 { A[0] = 9; return A[0]; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A local `[N]mut` array's elements are written the same way by every path") {
    // The binding keeps the whole array from being reassigned, its `mut` elements stay writable
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [2]mut i32{ 1, 2 };
            let s: []mut i32 = a;
            s[0] = 3;
            for (a) |&mut x| { x += 1; }
            a[1] += 10;
            let p = ^mut a[1];
            *p += 30;
            return a[0] * 10 + a[1];
        };
    )") == 40 + 43);
}

} // namespace ghoti::tests
