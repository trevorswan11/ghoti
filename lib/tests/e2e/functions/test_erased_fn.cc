#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "module/sema/error.hh"

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("an erased `fn(...)` local holds a plain function or a capturing closure") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        pub const main = fn(): i32 {
            let mut base: i32 = 20;
            let near = fn(a: i32, b: i32): i32 { return a + b + base; };
            let mut f: dyn Fn(a: i32, b: i32): i32 = add;
            let x = f(1, 2);
            f = near;
            return x + f(3, 4);
        };
    )") == 3 + 27);
}

TEST_CASE("an erased `fn(...)` struct field stores a capturing closure") {
    CHECK(helpers::compile_and_run(R"(
        const Handler = struct<'r> {
            on_event: dyn (Fn(code: i32): i32 + 'r),
            pub const fire = fn(&self, code: i32): i32 { return self.on_event(code); };
        };
        pub const main = fn(): i32 {
            let mut seen: i32 = 0;
            let record = fn(code: i32): i32 {
                seen += code;
                return seen;
            };
            let h = Handler{ .on_event = record };
            _ = h.fire(10);
            return h.fire(5) + seen;
        };
    )") == 15 + 15);
}

TEST_CASE("a non-generic function accepts a closure literal through an erased parameter") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(f: dyn Fn(n: i32): i32, v: i32): i32 { return f(f(v)); };
        pub const main = fn(): i32 {
            let mut step: i32 = 3;
            return twice(fn(n: i32): i32 { return n + step; }, 1) + twice(fn(n: i32): i32 {
                return n * 2;
            }, 5);
        };
    )") == 7 + 20);
}

TEST_CASE("an erased `fn(...)` is returned and called later") {
    CHECK(helpers::compile_and_run(R"(
        const IntFn = fn(n: i32): i32;
        const inc = fn(n: i32): i32 { return n + 1; };
        const pick = fn(double: bool): IntFn {
            if (double) { return fn(n: i32): i32 { return n * 2; }; }
            return inc;
        };
        pub const main = fn(): i32 {
            let a = pick(true);
            let b = pick(false);
            return a(20) + b(1);
        };
    )") == 40 + 2);
}

TEST_CASE("returning a capturing closure as an erased `fn(...)` is rejected") {
    const auto clause{GENERATE(as<std::string_view>{}, "", "|base| ", "|mut base| ")};
    CHECK(helpers::raised(fmt::format(R"(
        const IntFn = dyn Fn(n: i32): i32;
        const make = fn(base: i32): IntFn {{
            return fn(n: i32): i32 {}{{ return n + base; }};
        }};
    )",
                                      clause),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("a capturing closure is still returned by its own type through `auto`") {
    CHECK(helpers::compile_and_run(R"(
        const make = fn(base: i32): auto {
            return fn(n: i32): i32 { return n + base; };
        };
        pub const main = fn(): i32 {
            let add_ten = make(10);
            let erased: dyn Fn(n: i32): i32 = add_ten;
            return add_ten(1) + erased(2);
        };
    )") == 11 + 12);
}

TEST_CASE("a `^fn(...)` is nullable and compares against `nullptr`") {
    CHECK(helpers::compile_and_run(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        pub const main = fn(): i32 {
            let mut p: ^fn(n: i32): i32 = nullptr;
            let mut score: i32 = 0;
            if (p == nullptr) { score += 1; }
            p = inc;
            if (p != nullptr) { score += 10; }
            return score + p(4) + (*p)(5);
        };
    )") == 11 + 5 + 6);
}

TEST_CASE("an erased `fn(...)` is two pointers wide and an `extern fn` is one") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let erased = @sizeOf(dyn Fn(n: i32): i32);
            let thin = @sizeOf(extern fn(n: i32): i32);
            return @intCast(i32, erased / thin);
        };
    )") == 2);
}

TEST_CASE("a module-scope erased `fn(...)` global is initialized from a function") {
    CHECK(helpers::compile_and_run(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        const Table = struct { op: fn(n: i32): i32 };
        const table = Table{ .op = inc };
        let mut current: fn(n: i32): i32 = inc;
        pub const main = fn(): i32 {
            return table.op(40) + current(0);
        };
    )") == 41 + 1);
}

TEST_CASE("A compile-time struct, array or union of functions keeps them callable at runtime") {
    CHECK(helpers::compile_and_run(R"(
        const Proc = struct { scale: u8, poly: fn(x: i32): i32, finalize: fn(x: i32): i32 };
        const Pick = union(enum) { one: fn(x: i32): i32, none: void };
        const double = fn(x: i32): i32 { return x * 2; };
        const negate = fn(x: i32): i32 { return -x; };
        const proc: Proc = .{ .scale = 3, .poly = double, .finalize = negate };
        const run = fn(comptime p: Proc, x: i32): i32 { return p.finalize(p.poly(x)) * p.scale; };
        const all = fn(comptime ops: [2]fn(x: i32): i32, x: i32): i32 {
            return ops[0](x) + ops[1](x);
        };
        const pick = fn(comptime p: Pick, x: i32): i32 {
            return match (p) { .one(|f|) => f(x), .none => 0 };
        };
        pub const main = fn(): i32 {
            if (run(proc, 5) != -30) { return 1; }
            if (all(.{ double, negate }, 7) != 7) { return 2; }
            if (pick(.{ .one = negate }, 9) != -9) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("an erased `fn(...)` never flows back into a thin `extern fn(...)`") {
    helpers::expect_compile_error(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        const run = fn(f: fn(n: i32): i32): i32 {
            let thin: extern fn(n: i32): i32 = f;
            return thin(1);
        };
        pub const main = fn(): i32 { return run(inc); };
    )");
}

TEST_CASE("an erased `fn(...)` cannot be an `extern struct` field") {
    CHECK(helpers::raised("const S = extern struct { cb: fn(n: i32): i32 };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    helpers::expect_accepted("const S = extern struct { cb: extern fn(n: i32): i32 };");
}

TEST_CASE("a function literal bound to a `fn(...)`-typed const is a callable value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut k: i32 = 5;
            let plain: dyn Fn(n: i32): i32 = fn(n: i32): i32 { return n * 2; };
            let near: dyn Fn(n: i32): i32 = fn(n: i32): i32 { return n + k; };
            return plain(10) + near(1);
        };
    )") == 20 + 6);
}

TEST_CASE("`dyn Fn(...)` is sugar for the erased `fn(...)` under every indirection") {
    CHECK(helpers::compile_and_run(R"(
        const Op = dyn Fn(n: i32): i32;
        const apply = fn(f: &dyn Fn(n: i32): i32, v: i32): i32 { return f(v); };
        const maybe = fn(f: ^dyn Fn(): i32): i32 {
            if (f == nullptr) { return 0; }
            return f();
        };
        pub const main = fn(): i32 {
            let mut k: i32 = 5;
            let op: Op = fn(n: i32): i32 { return n + k; };
            const seven = fn(): i32 { return 7; };
            let same: dyn Fn(n: i32): i32 = op;
            return apply(op, 1) + maybe(seven) + maybe(nullptr) + same(0);
        };
    )") == 6 + 7 + 0 + 5);
}

TEST_CASE("a user interface named `Fn` still works beside the `dyn Fn(...)` sugar") {
    CHECK(helpers::compile_and_run(R"(
        const Fn = interface { Out: type; pub const get = fn(&self): Out; };
        const Box = struct { v: i32 };
        impl Fn for Box {
            const Out = i32;
            pub const get = fn(&self): i32 { return self.v; };
        }
        const read = fn(x: &dyn Fn(Out = i32)): i32 { return x.get(); };
        const call = fn(f: dyn Fn(): i32): i32 { return f(); };
        const nine = fn(): i32 { return 9; };
        pub const main = fn(): i32 {
            let b = Box{ .v = 3 };
            return read(&b) + call(nine);
        };
    )") == 3 + 9);
}

TEST_CASE("a function literal spells a `fn(...)` return type directly before its body") {
    CHECK(helpers::compile_and_run(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        const pick = fn(twice: bool): fn(n: i32): i32 {
            if (twice) { return fn(n: i32): i32 { return n * 2; }; }
            return inc;
        };
        const pick_thin = fn(): fn(n: i32): i32 { return inc; };
        const pick_sugar = fn(): dyn Fn(n: i32): i32 { return inc; };
        pub const main = fn(): i32 {
            let a = pick(true);
            return a(10) + pick_thin()(1) + pick_sugar()(2);
        };
    )") == 20 + 2 + 3);
}

TEST_CASE("a call result is called directly, chained through returned callables") {
    CHECK(helpers::compile_and_run(R"(
        const Step = fn(n: i32): i32;
        const add_one = fn(n: i32): i32 { return n + 1; };
        const pick = fn(): Step { return add_one; };
        const Maker = fn(): Step;
        const make_maker = fn(): Maker { return pick; };
        pub const main = fn(): i32 {
            return pick()(1) + make_maker()()(40);
        };
    )") == 2 + 41);
}

TEST_CASE("A borrowing closure can't escape however the returned value holds it (#566)") {
    SECTION("Through a `let` erased into `fn(...)`") {
        CHECK(helpers::raised(R"(
        const mk = fn(): dyn Fn(x: i32): i32 {
            let mut k: i32 = 3;
            let f = fn(x: i32): i32 { k += 1; return x * k; };
            let g: dyn Fn(x: i32): i32 = f;
            return g;
        };
        pub const main = fn(): i32 { let s = mk(); return s(4); };
    )",
                              sema::error::BORROW_OUTLIVED));
    }

    SECTION("As the literal itself, or a generic one") {
        const auto literal{GENERATE("fn(n: i32): i32 { return n + off; }",
                                    "fn(x: auto): i32 { return @as(i32, @intCast(x)) + off; }")};
        CHECK(helpers::raised(fmt::format(R"(
        const IntFn = dyn Fn(n: i32): i32;
        const make = fn(off: i32): IntFn {{ return {}; }};
        pub const main = fn(): i32 {{ return make(3)(4); }};
    )",
                                          literal),
                              sema::error::BORROW_OUTLIVED));
    }

    SECTION("In a struct field") {
        CHECK(helpers::raised(R"(
        const H = struct<'r> { f: dyn (Fn(x: i32): i32 + 'r) };
        const mk = fn(): H {
            let mut k: i32 = 3;
            return .{ .f = fn(x: i32): i32 { k += 1; return x * k; } };
        };
        pub const main = fn(): i32 { let s = mk(); return s.f(4); };
    )",
                              sema::error::BORROW_OUTLIVED));
    }

    SECTION("In an array element") {
        CHECK(helpers::raised(R"(
        const mk = fn(): [1]dyn Fn(x: i32): i32 {
            let mut k: i32 = 3;
            return .{ fn(x: i32): i32 { k += 1; return x * k; } };
        };
        pub const main = fn(): i32 { let s = mk(); return s[0](4); };
    )",
                              sema::error::BORROW_OUTLIVED));
    }

    SECTION("A closure of copies may leave") {
        CHECK(helpers::compile_and_run(R"(
        const mk = fn(): auto {
            let k: i32 = 3;
            return fn(x: i32): i32 { return x * k; };
        };
        pub const main = fn(): i32 { let s = mk(); return s(4); };
    )") == 12);
    }
}

// #1531: a `[]fn(...)`'s pointer addresses the callables, where a `^fn(...)` is one
TEST_CASE("a slice of `fn(...)` values is indexed, iterated and called") {
    const auto use{
        GENERATE(as<std::string_view>{},
                 "let fs = pick(); return fs[i]();",
                 "return pick()[i]();",
                 "return pick()[1]();",
                 "let fs = pick(); let tail = fs[1..]; return tail[i - 1]();",
                 "return TABLE[i]();",
                 "let h = Holder{ .fs = pick() }; return h.fs[i]();",
                 "let mut t: i32 = -1; for (pick()) |f| { t += f(); } return t;",
                 "let fs = pick(); let mut t: i32 = -1; for (fs) |&f| { t += f(); } return t;",
                 "let fs = pick(); let r = &fs[i]; return r();",
                 "let fs = pick(); let p = fs.ptr; return p[i]() + (*p)() - p();")};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const one = fn(): i32 {{ return 1; }};
        const two = fn(): i32 {{ return 2; }};
        const TABLE: []fn(): i32 = &.{{ one, two }};
        const Holder = struct<'r> {{ fs: []'r fn(): i32 }};
        const pick = fn(): []fn(): i32 {{ return &.{{ one, two }}; }};
        pub const main = fn(): i32 {{
            let mut i: usize = 1;
            _ = &mut i;
            {}
        }};
    )",
                                               use)) == 2);
}

TEST_CASE("a `[]mut fn(...)` slice is written and then called") {
    const auto write{GENERATE(as<std::string_view>{},
                              "fs[i] = two;",
                              "fs[1] = two;",
                              "fs[i] = near;",
                              "for (fs) |&mut f| { f = two; }",
                              "for (fs) |^mut f| { *f = two; }",
                              "let p = fs.ptr; p[i] = two;",
                              "put(dyn Fn(): i32, ^mut fs[i], two);")};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const one = fn(): i32 {{ return 1; }};
        const two = fn(): i32 {{ return 2; }};
        const put = fn(comptime T: type, at: ^mut T, value: T): void {{ *at = value; }};
        pub const main = fn(): i32 {{
            let mut i: usize = 1;
            _ = &mut i;
            let near = fn(): i32 {{ return 1 + @intCast(i32, i); }};
            _ = near;
            let mut table = [_]dyn Fn(): i32{{ one, one }};
            let fs: []mut dyn Fn(): i32 = table[..];
            {}
            return fs[i]() * 10 + table[1]();
        }};
    )",
                                               write)) == 22);
}

TEST_CASE("the address of a `fn(...)` in memory gives a `^fn(...)` the callable there") {
    CHECK(helpers::compile_and_run(R"(
        const F = fn(): i32;
        const one = fn(): i32 { return 1; };
        const two = fn(): i32 { return 2; };
        const run = fn(f: ^F): i32 { return f(); };
        const read = fn(comptime T: type, p: ^T): T { return *p; };
        pub const main = fn(): i32 {
            let mut f: F = one;
            f = two;
            let p: ^F = ^f;
            return p() + run(^f) * 10 + read(F, ^f)() * 100;
        };
    )") == 222);
}

TEST_CASE("a `^fn(...)` isn't the address of memory holding one") {
    CHECK(helpers::raised(R"(
        const F = fn(): i32;
        const one = fn(): i32 { return 1; };
        const put = fn(comptime T: type, at: ^mut T, value: T): void { *at = value; };
        pub const main = fn(): i32 {
            let p: ^F = one;
            put(F, p, one);
            return 0;
        };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("a slice of `fn(...)` values is called at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const one = fn(): i32 { return 1; };
        const two = fn(): i32 { return 2; };
        const sum = fn(comptime fs: []fn(): i32): i32 { return fs[0]() + fs[1](); };
        const RESULT = sum(&.{ one, two });
        pub const main = fn(): i32 { return RESULT; };
    )") == 3);
}

TEST_CASE("a `fn` is one word, and its nullable form is `^fn`") {
    CHECK(helpers::compile_and_run(R"(
        const PTR = @sizeOf(usize);
        const State = struct<'r> { base: i64, name: []'r u8 };
        const step = fn(s: State, n: &mut i64): bool { *n += s.base; return s.name.len == 2; };
        const id = fn(x: auto): i32 { return x; };
        const inc = fn(x: i32): i32 { return x + 1; };

        pub const main = fn(): i32 {
            if (@sizeOf(fn(): void) != PTR or @sizeOf(^fn(): void) != PTR) return 1;
            if (@sizeOf(dyn Fn(): void) != 2 * PTR or @sizeOf(^dyn Fn(): void) != 2 * PTR) return 2;

            let f: fn(s: State, n: &mut i64): bool = step;
            let mut n: i64 = 1;
            if (!f(.{ .base = 4, .name = "ab" }, &mut n) or n != 5) return 3;

            let mut p: ^fn(x: i32): i32 = nullptr;
            if (p != nullptr) return 4;
            p = inc;
            if (p == nullptr or p(4) != 5) return 5;

            let of_generic: fn(x: i32): i32 = id;
            let literal: fn(x: i32): i32 = fn(x: auto): i32 { return x * 2; };
            let wide: dyn Fn(x: i32): i32 = of_generic;
            return of_generic(1) + literal(2) + wide(3) - 8;
        };
    )") == 0);
}

TEST_CASE("the address of memory holding a `fn` is told apart from a `^fn`") {
    const auto [type, field]{GENERATE(table<std::string_view, std::string_view>(
        {{"fn(x: i32): i32", "F"}, {"dyn Fn(x: i32): i32", "dyn (Fn(x: i32): i32 + 'static)"}}))};
    CAPTURE(type);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const inc = fn(x: i32): i32 {{ return x + 1; }};
        const F = {0};
        const S = struct {{ n: i32, f: {1} }};
        const go = fn(f: ^{0}): i32 {{ return f(4); }};
        const by_ref = fn(f: &{0}): i32 {{ return f(4); }};

        pub const main = fn(): i32 {{
            let s: S = .{{ .n = 1, .f = inc }};
            let held = ^s.f;
            let both = [_]F{{ inc, inc }};
            let first = both[..].ptr;
            return held(4) + go(^s.f) + go(^inc) + go(inc) + first(4) + (*first)(4) +
                   by_ref(&s.f) + by_ref(&inc) - 40;
        }};
    )",
                                               type,
                                               field)) == 0);
}

TEST_CASE("a closure that captures has no room in a `fn`") {
    const auto* use{
        GENERATE("let f: fn(x: i32): i32 = add; return f(1);",
                 "return apply(add, 1);",
                 "let s: S = .{ .f = add }; return s.f(1);",
                 "let f: fn(x: i32): i32 = fn(x: auto): i32 { return x + k; }; return f(1);")};
    const auto source{[&](std::string_view type) {
        std::string body{use};
        if (type != "fn(") {
            for (usize at{0}; (at = body.find(": fn(x: i32)", at)) != std::string::npos; ++at) {
                body.replace(at + 2, 3, type);
            }
        }
        return fmt::format(R"(
const S = struct{2};
const apply = fn(f: {0}x: i32): i32, v: i32): i32 {{ return f(v); }};
pub const main = fn(): i32 {{
    let mut k: i32 = 40;
    k += 1;
    let add = fn(x: i32): i32 {{ return x + k; }};
    _ = &add;
    {1}
}};
)",
                           type,
                           body,
                           type == "fn(" ? "{ f: fn(x: i32): i32 }"
                                         : "<'r> { f: dyn (Fn(x: i32): i32 + 'r) }");
    }};
    CAPTURE(use);
    CHECK(helpers::raised(source("fn("), sema::error::CLOSURE_IN_THIN_FN));
    CHECK(helpers::compile_and_run(source("dyn Fn(")) == 42);
}

TEST_CASE("`extern fn` is for C's conventions, and an `extern` type holds no other") {
    CHECK(helpers::raised("const F = extern fn(x: i32) callconv(.auto): i32;",
                          sema::error::EXTERN_FN_AUTO_CALLCONV));
    CHECK(helpers::raised("const F = fn(x: i32) callconv(.c): i32; const f: F = undefined;",
                          sema::error::CALLCONV_REQUIRES_EXTERN_FN));
    CHECK(helpers::raised("const S = extern struct { f: fn(x: i32): i32 };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(helpers::raised("const S = extern struct { f: dyn Fn(x: i32): i32 };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(
        helpers::raised("const f = fn(x: i32) callconv(.c): i32 { return x; }; "
                        "pub const main = fn(): i32 { let g: fn(x: i32): i32 = f; return g(0); };",
                        sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
