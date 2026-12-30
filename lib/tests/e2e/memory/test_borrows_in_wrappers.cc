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

// An iterator whose type says that what it gives outlives it, and others made of any iterator
constexpr std::string_view WRAPPERS{R"(
    const Items = fn<'r>(comptime R: type): type where R: 'r { return struct {
        rest: []'r i32,
        pub const next = fn(&mut self): builtin.Option(&'r i32) {
            let rest = self.rest; if (rest.len == 0) return .none;
            self.rest = rest[1..]; return .some(&rest[0]); };
    }; };
    impl(R: type) builtin.Iterator for Items(R) { const Item = R; }
    const Wrap = fn(comptime I: type): type { return struct { inner: I }; };
    impl(I: type) builtin.Iterator for Wrap(I) where I: builtin.Iterator {
        const Item = I.Item;
        pub const next = fn(&mut self): builtin.Option(Item) { return self.inner.next(); };
    }
    const Count = fn(comptime I: type): type { return struct { inner: I, at: i32 }; };
    impl(I: type) builtin.Iterator for Count(I) where I: builtin.Iterator {
        const Item = struct { i32, I.Item };
        pub const next = fn(&mut self): builtin.Option(Item) {
            let x = self.inner.next()?; self.at += 1; return .some(.{ self.at, x }); };
    }
    const Both = fn(comptime A: type, comptime B: type): type {
        return struct { a: A, b: B, is_past: bool = false,
            pub const swap = fn(&mut self): void { let a = self.a; self.a = self.b; self.b = a; };
            pub const copy = fn(&mut self): void { self.a = self.b; };
        }; };
    impl(A: type, B: type) builtin.Iterator for Both(A, B)
        where A: builtin.Iterator, B: builtin.Iterator(Item = A.Item) {
        const Item = A.Item;
        pub const next = fn(&mut self): builtin.Option(Item) {
            if (!self.is_past) { if (self.a.next()) |x| return .some(x); self.is_past = true; }
            return self.b.next(); };
    }
    const Out = fn(comptime T: type): type { return struct { two: T,
        pub const copy = fn(&mut self): void { self.two.copy(); }; }; };
    const items = fn(xs: &[2]i32): Items(&i32) { return .{ .rest = xs[..] }; };
    const wrap = fn(i: auto): Wrap(@TypeOf(i)) { return .{ .inner = i }; };
    const count = fn(i: auto): Count(@TypeOf(i)) { return .{ .inner = i, .at = 0 }; };
    const both = fn(a: auto, b: auto): Both(@TypeOf(a), @TypeOf(b)) { return .{ .a = a, .b = b }; };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let xs = [_]i32{{ 1, 2 }}; let ys = [_]i32{{ 3, 4 }}; _ = &ys;
            {}
        }};
    )",
                       WRAPPERS,
                       body);
}

} // namespace

TEST_CASE("An iterator is wrapped by another whatever its type says of its regions") {
    const auto [made, wanted]{GENERATE(table<std::string_view, u32>({
        {"wrap(items(&xs))", 12},
        {"wrap(wrap(items(&xs)))", 12},
        {"both(items(&xs), items(&ys))", 1'234},
        {"wrap(both(items(&xs), items(&ys)))", 1'234},
        {"both(wrap(items(&xs)), wrap(items(&ys)))", 1'234},
        {"wrap(both(both(items(&xs), items(&xs)), both(items(&ys), items(&ys))))", 12'123'434},
    }))};
    CAPTURE(made);
    CHECK(
        helpers::compile_and_run(program(fmt::format("let mut it = {}; let mut n: i32 = 0;"
                                                     "while (it.next()) |x| {{ n = n * 10 + *x; }}"
                                                     "return if (n == {}) 1 else 0;",
                                                     made,
                                                     wanted))) == 1);
    // One that gives a pair has each half borrow what the item does
    CHECK(helpers::compile_and_run(
              program(fmt::format("let mut it = count({}); let mut n: i32 = 0;"
                                  "while (it.next()) |x| {{ n = n * 10 + *x.1; }}"
                                  "return if (n == {}) 1 else 0;",
                                  made,
                                  wanted))) == 1);
}

TEST_CASE("What a wrapped iterator gives lasts as long as what it walks, not as long as itself") {
    const std::string_view made{GENERATE("wrap(items(&zs))",
                                         "both(items(&xs), items(&zs))",
                                         "both(items(&zs), items(&xs))",
                                         "wrap(both(items(&xs), items(&zs)))")};
    CAPTURE(made);
    CHECK(helpers::raised(
        program(
            fmt::format("let mut kept: builtin.Option(&i32) = .none; {{ let zs = [_]i32{{ 5, 6 }};"
                        "let mut it = {}; kept = it.next(); }} return *kept!;",
                        made)),
        sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(
        program(
            fmt::format("let mut kept: builtin.Option(&i32) = .none; {{ let zs = [_]i32{{ 5, 6 }};"
                        "let mut it = count({}); kept = .some(it.next()!.1); }}"
                        "return *kept!;",
                        made)),
        sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program("let mut kept: builtin.Option(&i32) = .none; { let mut "
                                           "it = wrap(items(&xs)); kept = it.next(); }"
                                           "return *kept!;")) == 1);
}

TEST_CASE("A method that moves a borrow from one field to another is followed") {
    const auto with{[](std::string_view moves) {
        return program(fmt::format("let mut kept = items(&xs); {{ let zs = [_]i32{{ 5, 6 }};"
                                   "let mut two = both(items(&xs), items(&xs)); two.b = items(&zs);"
                                   "let mut out = Out(@TypeOf(two)){{ .two = two }}; _ = &mut out;"
                                   "{} kept = two.a; }}"
                                   "return *kept.next()!;",
                                   moves));
    }};
    CHECK(helpers::raised(with("two.swap();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("two.copy();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("two.a = two.b;"), sema::error::BORROW_OUTLIVED));
    // Nor is it lost in a struct that holds that one
    CHECK(helpers::raised(with("out.copy(); two.a = out.two.a;"), sema::error::BORROW_OUTLIVED));
    // One that moves nothing leaves each where it was
    CHECK(helpers::compile_and_run(with("_ = two.next();")) == 2);
}

} // namespace ghoti::tests
