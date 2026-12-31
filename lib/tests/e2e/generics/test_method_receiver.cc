#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("A method calls a sibling &self method through the `self.m()` sugar") {
    CHECK(helpers::compile_and_run(R"(
        const File = struct {
            handle: i32,
            pub const write = fn(&self, n: i32): i32 {
                return self.handle + n;
            };
            pub const writeAll = fn(&self, n: i32): i32 {
                return self.write(n);
            };
        };
        pub const main = fn(): i32 {
            let mut f = File{ .handle = 10 };
            return f.writeAll(5);
        };
    )") == 15);
}

TEST_CASE("A `&mut self` method calls a sibling `&mut self` method via `self.m()`") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            n: i32,
            pub const bump = fn(&mut self): void {
                self.n = self.n + 1;
            };
            pub const bump3 = fn(&mut self): void {
                self.bump();
                self.bump();
                self.bump();
            };
        };
        pub const main = fn(): i32 {
            let mut c = Counter{ .n = 0 };
            c.bump3();
            return c.n;
        };
    )") == 3);
}

TEST_CASE("A method calls a method on a `^T` field via `self.field.m()`") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct {
            base: i32,
            pub const get = fn(&self, k: i32): i32 {
                return self.base + k;
            };
        };
        const Outer = struct {
            inner: ^Inner,
            pub const go = fn(&self, k: i32): i32 {
                return self.inner.get(k);
            };
        };
        pub const main = fn(): i32 {
            let mut i = Inner{ .base = 100 };
            let mut o = Outer{ .inner = ^i };
            return o.go(7);
        };
    )") == 107);
}

TEST_CASE("A method calls a method on a `&T` field via `self.field.m()`") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct {
            base: i32,
            pub const get = fn(&self): i32 {
                return self.base;
            };
        };
        const Outer = struct<'r> {
            inner: &'r Inner,
            pub const go = fn(&self): i32 {
                return self.inner.get();
            };
        };
        pub const main = fn(): i32 {
            let mut i = Inner{ .base = 42 };
            let o = Outer{ .inner = &i };
            return o.go();
        };
    )") == 42);
}

TEST_CASE("A method that writes its receiver needs a view that may write") {
    const std::string_view call{
        GENERATE("const f = fn(a: &C): void { a.inc(); };",
                 "const f = fn(a: &C): void { a.up(); };",
                 "const f = fn(a: &C): void { Up.up(a); };",
                 "const f = fn(a: &impl Up): void { a.up(); };",
                 "const f = fn(a: &C): void { let p = a; p.inc(); };",
                 "const f = fn(a: &C): void { let p: ^C = ^*a; p.inc(); };")};
    CAPTURE(call);
    constexpr std::string_view DECLS{R"(
const C = struct { x: i32, pub const inc = fn(&mut self): void { self.x += 1; }; };
const Up = interface { pub const up = fn(&mut self): void; };
impl Up for C { pub const up = fn(&mut self): void { self.x += 1; }; }
)"};
    CHECK(helpers::raised(fmt::format("{}{}\npub const main = fn(): i32 {{ let c: C = .{{ .x = 1 "
                                      "}}; f(&c); return c.x; }};\n",
                                      DECLS,
                                      call),
                          sema::error::ASSIGNMENT_TO_CONST));
}

} // namespace ghoti::tests
