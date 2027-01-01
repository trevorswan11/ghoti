#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

// The same GIR, or the same effects with values computed in another place
[[nodiscard]] auto builds(const helpers::build_check& outcome) -> bool { return outcome.built; }

} // namespace

TEST_CASE("A function item is an erased `fn`, and a `let` naming it calls it directly") {
    const auto outcome{built_source(R"(
        const apply = fn(f: fn(x: i32): i32, v: i32): i32 { return f(v); };
        const inc = fn(x: i32): i32 { return x + 1; };
        pub const main = fn(): i32 {
            let g: fn(x: i32): i32 = inc;
            let h = inc;
            let mut m: fn(x: i32): i32 = inc;
            m = inc;
            return apply(g, 1) + g(2) + h(3) + apply(h, 4) + m(5);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A closure stores each capture by value, borrowed or by `&mut`") {
    const auto outcome{built_source(R"(
        const apply = fn(f: dyn Fn(x: i32): i32, v: i32): i32 { return f(v); };
        pub const main = fn(): i32 {
            let mut base: i32 = 3;
            let add = fn(x: i32): i32 |base| { return x + base; };
            base = 4;
            let mut total: i32 = 0;
            let bump = fn(): void { total = total + 1; };
            bump();
            bump();
            let s = [3]i32{ 1, 2, 3 };
            let sum = fn(): i32 { return s[0] + s[2]; };
            return apply(add, 1) + add(2) + total + sum();
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A local function captures only `const`s and is called by its own name") {
    const auto outcome{built_source(R"(
        const apply = fn(f: fn(x: i32): i32, v: i32): i32 { return f(v); };
        pub const main = fn(): i32 {
            const k: i32 = 5;
            let twice = fn(x: i32): i32 { return x * 2 + k; };
            const setit = fn(c: &mut i32): void { *c = 9; };
            let mut v: i32 = 0;
            setit(&mut v);
            return twice(3) + apply(twice, 4) + fn(x: i32): i32 { return x * 3; }(v);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A capturing generic local function takes its environment and recurses by name") {
    const auto outcome{built_source(R"(
        pub const main = fn(): i32 {
            let off: i32 = 1;
            let f = fn(x: auto): i32 {
                if (x == 0) { return off; }
                return f(x - 1) + off;
            };
            let twice = fn(x: auto): @TypeOf(x) { return x * 2; };
            return f(@as(i32, 3)) + twice(@as(i32, 4)) + f(@as(u8, 2));
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A local generic of each generic instance is its own") {
    const auto outcome{built_source(R"(
        const outer = fn(comptime T: type, base: T): T {
            let f = fn(x: auto): T { return base + @as(T, @intCast(x)); };
            return f(@as(u8, 1)) + f(@as(i64, 2));
        };
        pub const main = fn(): i32 {
            return outer(i32, 10) + @as(i32, @intCast(outer(i64, 20)));
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A closure's own name is the closure itself and `.thunk` its body") {
    const auto outcome{built_source(R"(
        pub const main = fn(): i32 {
            let mut calls: i32 = 0;
            let fact = fn(n: i32): i32 {
                calls = calls + 1;
                if (n <= 1) { return 1; }
                return n * fact(n - 1);
            };
            let mut offset: i32 = 7;
            let add = fn(x: i32): i32 { return x + offset; };
            let thunk = add.thunk;
            return fact(5) + calls + thunk(&mut add, 5);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A `^fn` is a nullable erased callable and `&f` is the function itself") {
    const auto outcome{built_source(R"(
        const apply = fn(func: ^fn(x: i32): i32, val: i32): i32 { return func(val); };
        const double_it = fn(x: i32): i32 { return x * 2; };
        const target = fn(x: i32): i32 { return x + 1; };
        const BinOp = fn(lhs: i32, rhs: i32): i32;
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        const fold = fn(op: BinOp, x: i32, y: i32): i32 { return op(x, y); };
        pub const main = fn(): i32 {
            let mut fptr: ^fn(n: i32): i32 = target;
            let r: &fn(x: i32): i32 = &double_it;
            return apply(double_it, 5) + fptr(42) + apply(r, 1) + fold(add, 1, 2);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A function passed to a `comptime` parameter is a copy of it the instance calls") {
    const auto outcome{built_source(R"(
        const inc = fn(x: i32): i32 { return x + 1; };
        const apply = fn(comptime f: dyn Fn(n: i32): i32, v: i32): i32 { return f(f(v)); };
        pub const main = fn(): i32 {
            let step: i32 = 3;
            return apply(inc, 40) + apply(fn(x: i32): i32 { return x + step; }, 36);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A generic function is a value of its own type") {
    const auto outcome{built_source(R"(
        const apply = fn(g: auto, v: i32): i32 { return g(v); };
        const twice = fn(x: auto): @TypeOf(x) { return x * 2; };
        const doubled = apply(twice, 21);
        pub const main = fn(): i32 { return apply(twice, 1) + doubled; };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A closure at compile time writes the memory it borrows") {
    const auto run{helpers::analyze_accepted(R"(
        const sum_with = fn(n: i32, bias: i32): i32 {
            let mut s: i32 = 0;
            let add = fn(x: i32): void { s += x + bias; };
            for (0..n) |i| { add(@intCast(i)); }
            return s;
        };
        const total = sum_with(3, 1);
        pub const main = fn(): i32 { return total; };
    )")};
    CHECK(run.gir().contains("ret i32 6"));
}

TEST_CASE("`@call` modifiers mark the call or run it at compile time") {
    const auto outcome{built_source(R"(
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        const square = fn(x: i32): i32 { return x * x; };
        const count = fn(n: i32, acc: i32): i32 {
            if (n == 0) { return acc; }
            return @call(.always_tail, count, n - 1, acc + 1);
        };
        pub const main = fn(): i32 {
            let mut out: i32 = @call(.auto, add, 1, 2);
            out += @call(.never_inline, add, 3, 4);
            const folded = @call(.compile_time, square, 4);
            return out + folded + count(10, 0);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A returned failure runs the errdefers in scope with its residual") {
    const auto outcome{built_source(R"(
        const Result = fn(comptime T: type, comptime E: type): type {
            return union(enum) { ok: T, err: E };
        };
        impl(T: type, E: type) builtin.Unwrappable for Result(T, E) {
            const Output = T;
            const Residual = E;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? T, E) {
                return match (self) {
                    .ok(|&mut? v|) => .{ .@"continue" = v },
                    .err(|e|) => .{ .@"break" = e },
                };
            };
        }
        impl(T: type, E: type) builtin.Rewrappable for Result(T, E) {
            const Residual = E;
            pub const from_residual = fn(r: E): @This() { return .{ .err = r }; };
        }
        const R = Result(i32, u8);
        const work = fn(mode: i32, log: ^mut i32): R {
            defer *log = *log * 10 + 1;
            errdefer |e| *log = *log * 10 + @as(i32, e);
            if (mode == 0) { return R{ .err = 7 }; }
            let r: R = if (mode == 2) .{ .err = 3 } else .{ .ok = 9 };
            return r;
        };
        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            _ = work(2, ^mut log);
            return log;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A function in a constant struct is called through its field") {
    const auto outcome{built_source(R"(
        const inc = fn(x: i32): i32 { return x + 1; };
        const Config = struct { poly: fn(x: i32): i32, scale: i32 };
        const C = Config{ .poly = inc, .scale = 2 };
        pub const main = fn(): i32 { return C.poly(3) * C.scale; };
    )")};
    CHECK(builds(outcome));

    // The global holds the function itself, which codegen pairs with its trampoline
    const auto  run{helpers::analyze_accepted(R"(
        const inc = fn(x: i32): i32 { return x + 1; };
        const Config = struct { poly: fn(x: i32): i32, scale: i32 };
        const C = Config{ .poly = inc, .scale = 2 };
        pub const main = fn(): i32 { return C.poly(3) * C.scale; };
    )")};
    const auto& globals{run.out().gir->get_globals()};
    const auto  global{std::ranges::find_if(globals, [](const auto g) { return g->name == "C"; })};
    REQUIRE(global != globals.end());
    REQUIRE((*global)->const_init);
    const auto& init{run.pool().value_at(*(*global)->const_init).data};
    REQUIRE(init.is<ip::aggregate_value>());
    const auto field{init.as<ip::aggregate_value>().elements.front()};
    REQUIRE(field);
    const auto& poly{run.pool().value_at(*field).data};
    REQUIRE(poly.is<std::string>());
    CHECK(poly.as<std::string>() == "inc");
}

TEST_CASE("A call leaving defaulted arguments off goes to the declaration's wrapper") {
    const auto outcome{built_source(R"(
        const add = fn(a: i32, b: i32 = 2, c: i32 = a + 1): i32 { return a + b + c; };
        const pick = fn(comptime T: type, x: T, y: T = 7): T { return if (x > y) x; else y; };
        pub const f = fn(): i32 { return add(1) + add(1, 5) + pick(i32, 3); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A method's defaults reach calls through a value and through its type") {
    const auto outcome{built_source(R"(
        const Counter = struct {
            value: i32,
            pub const bump = fn(&mut self, by: i32 = 1): void { self.value += by; };
            pub const get = fn(&self, offset: i32 = 0): i32 { return self.value + offset; };
        };
        pub const f = fn(): i32 {
            let mut c: Counter = .{ .value = 5 };
            c.bump();
            Counter.bump(&mut c);
            return c.get() + Counter.get(&c);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`^r` of a reference is the address the reference holds") {
    const auto outcome{built_source(R"(
        const Holder = struct<'r> { r: &'r i32 };
        pub const main = fn(): i32 {
            let mut x: i32 = 40;
            let r: &i32 = &x;
            let p: ^i32 = ^r;
            let h = Holder{ .r = &x };
            let q: ^i32 = ^(h.r);
            let rm: &mut i32 = &mut x;
            let pm = ^mut rm;
            *pm = 1;
            return *p + *q;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("Generics, closures and references to them become erased `fn`s") {
    const auto outcome{built_source(R"(
        const Op = struct<'r> { f: dyn (Fn(n: i32): i32 + 'r) };
        const apply = fn(g: dyn Fn(n: i32): i32, v: i32): i32 { return g(v); };
        const apply_ptr = fn(g: ^dyn Fn(n: i32): i32, v: i32): i32 { return g(v); };
        const fixed = fn(comptime g: dyn Fn(n: i32): i32, v: i32): i32 { return g(v); };
        const twice = fn(x: auto): @TypeOf(x) { return x * 2; };
        pub const main = fn(): i32 {
            let off: i32 = 2;
            let g = fn(x: auto): i32 { return @as(i32, @intCast(x)) + off; };
            let c = fn(x: i32): i32 { return x + off; };
            let mut h: dyn Fn(n: i32): i32 = g;
            h = twice;
            let p: ^dyn Fn(n: u8): i32 = g;
            let op: Op = .{ .f = g };
            return h(2) + p(@as(u8, 3)) + op.f(4) + apply(&c, 1) + apply(&g, 2) +
                   apply_ptr(twice, 8) + fixed(twice, 21);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("`.name` as a function names the member of the type it returns") {
    const auto outcome{built_source(R"(
        const T = struct {
            x: i32,
            const init = fn(): T { return T{ .x = 42 }; };
        };
        pub const main = fn(): i32 {
            let f: fn(): T = .init;
            return f().x;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A null `^fn` is zeroed, and `*p` calls what it holds") {
    const auto outcome{built_source(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        pub const main = fn(): i32 {
            let mut p: ^fn(n: i32): i32 = nullptr;
            let mut score: i32 = 0;
            if (p == nullptr) { score += 1; }
            p = inc;
            let q: ^fn(n: i32): i32 = ^inc;
            return score + p(4) + (*p)(5) + (*q)(6);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A C-variadic function reads its extra arguments through `va_list` storage") {
    const auto outcome{built_source(R"(
        const sum = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };
        pub const main = fn(): i32 { return sum(3, 1, 2, 4); };
    )")};
    CHECK(builds(outcome));

    const auto outside{helpers::analyze_rejected(R"(
        pub const f = fn(n: i32): i32 {
            let mut list: builtin.VaList = undefined;
            @cVaStart(^mut list);
            return n;
        };
    )")};
    CHECK(fmt::format("{}", outside.out().diagnostics)
              .contains("can only be used inside a C-variadic"));
}

TEST_CASE("A function literal a top-level statement discards is still checked") {
    const auto outcome{built_source(R"(
        const ap = fn(g: auto, v: i32): i32 { return g(v); };
        _ = fn(): i32 {
            let k: i32 = 5;
            return ap(fn(n: i32): i32 { return n + k; }, 1);
        };
        pub const main = fn(): i32 { return 3; };
    )")};
    CHECK(builds(outcome));

    const auto bad{helpers::analyze_rejected("_ = fn(): i32 { return true; };")};
    CHECK_FALSE(bad.out().diagnostics.empty());
}

TEST_CASE("A closure run at compile time keeps the copy it owns") {
    const auto run{helpers::analyze_accepted(R"(
        const run = fn(): i32 {
            let mut c: i32 = 0;
            let bump = fn(x: i32): i32 |mut c| { c += x; return c; };
            _ = bump(1);
            return bump(2) * 10 + c;
        };
        const result = run();
    )")};
    CHECK(run.int_value("result") == 30);
}

TEST_CASE("Local functions and interface methods take their defaults") {
    const auto outcome{built_source(R"(
        const Shape = interface {
            pub const scaled = fn(&self, by: i32 = 2, extra: i32 = 0): i32;
        };
        const Sq = struct { s: i32 };
        impl Shape for Sq {
            pub const scaled = fn(&self, by: i32, extra: i32): i32 { return self.s * by + extra; };
        }
        const through_dyn = fn(s: &dyn Shape): i32 { return s.scaled(); };
        const through_bound = fn(s: &impl Shape): i32 { return s.scaled(3); };
        pub const main = fn(): i32 {
            const twice = fn(x: i32, times: i32 = 2): i32 { return x * times; };
            let sq = Sq{ .s = 5 };
            return sq.scaled() + through_dyn(&sq) + through_bound(&sq) + twice(4);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A closure copies the pack it captures, or only its length") {
    const auto outcome{built_source(R"(
        const outer = fn(rest...): i32 {
            let len = fn(): i32 { return @intCast(rest.len); };
            let first = fn(): i32 { return @as(i32, @intCast(rest[0])); };
            return len() + first();
        };
        pub const main = fn(): i32 { return outer(5, 6, 7) + outer(@as(i64, 9)); };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A parameter's type may ask an earlier parameter's type") {
    const auto outcome{built_source(R"(
        const a = fn(b: i32, c: ^@TypeOf(b)): i32 { return b + *c; };
        pub const main = fn(): i32 { let x: i32 = 1; return a(2, ^x); };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A borrowing closure literal returned directly cannot escape its defining frame") {
    helpers::expect_diagnostics(
        R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            return fn(): i32 {
                n = n + 5;
                return n;
            };
        };
    )",
        sema::diagnostic{sema::error::BORROW_OUTLIVED, std::pair{3UZ, 12UZ}});
}

TEST_CASE("A borrowing closure bound to a local first still cannot escape via that local") {
    helpers::expect_diagnostics(
        R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            let g = fn(): i32 {
                n = n + 5;
                return n;
            };
            return g;
        };
    )",
        sema::diagnostic{sema::error::BORROW_OUTLIVED, std::pair{7UZ, 12UZ}});
}

TEST_CASE("An escaping closure is told how to copy each capture it borrows") {
    helpers::expect_diagnostics(
        R"(
        const make = fn(): auto {
            let mut n: i32 = 10;
            let mut k: i32 = 1;
            return fn(): i32 |&k| {
                n += k;
                return n;
            };
        };
    )",
        sema::diagnostic{sema::error::BORROW_OUTLIVED, std::pair{4UZ, 12UZ}});

    // A capturing generic is only called, so a plain copy of it is enough
    helpers::expect_diagnostics(
        R"(
        const make = fn(off: i32): auto {
            let g = fn(x: auto): i32 { return @as(i32, @intCast(x)) + off; };
            return fn(): i32 { return g(1); };
        };
        pub const main = fn(): i32 { let f = make(3); return f(); };
    )",
        sema::diagnostic{sema::error::BORROW_OUTLIVED, std::pair{3UZ, 12UZ}});
}

TEST_CASE("A `const` generic that captures can be listed as a copy") {
    helpers::expect_accepted(R"(
        const make = fn(off: i32): auto {
            const g = fn(x: auto): i32 { return @as(i32, @intCast(x)) + off; };
            return fn(): i32 |g| { return g(1); };
        };
        pub const main = fn(): i32 { let f = make(3); return f(); };
    )");
    helpers::expect_diagnostics(
        R"(
        const make = fn(): auto {
            const g = fn(x: auto): i32 { return @as(i32, @intCast(x)); };
            return fn(): i32 |g| { return g(1); };
        };
    )",
        sema::diagnostic{sema::error::ILLEGAL_CLOSURE_CAPTURE, std::pair{3UZ, 30UZ}});
}

TEST_CASE("`move` is an ordinary name") {
    helpers::expect_accepted("const f = fn(move: i32): i32 { return move + 1; };");
}

TEST_CASE("A non-capturing closure emits as a plain function, no environment") {
    auto       ctx{helpers::checked_program(R"(
        const outer = fn(): i32 {
            let add = fn(x: i32): i32 {
                return x;
            };
            return add(5);
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK_FALSE(dump.contains("alloca closure"));
    CHECK_FALSE(dump.contains("self: &closure"));
}

TEST_CASE("A VALUE capture loads once at env-construction and once at call time") {
    auto       ctx{helpers::checked_program(R"(
        const outer = fn(): i32 {
            let mut offset: i32 = 10;
            let add = fn(x: i32): i32 {
                return x + offset;
            };
            return add(5);
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK(dump.contains("fn closure"));
    CHECK(dump.contains("self: &mut closure"));
    CHECK(dump.contains("alloca closure"));
}

TEST_CASE("A closure in a probe outside a function has nothing to capture from") {
    helpers::expect_accepted("comptime { @assert(@compileErrors({\n"
                             "    let n = 1;\n"
                             "    _ = fn(): i32 |&n| { return n; };\n"
                             "})[0] == .illegal_closure_capture); }\n");
}

TEST_CASE("A function type written in parentheses has no `self`") {
    const auto source{GENERATE(as<std::string_view>{},
                               "const S = struct { x: (fn(self): i32) };\n",
                               "pub const f = fn(x: (fn(&self): i32)): void { _ = x; };\n")};
    CAPTURE(source);
    CHECK(helpers::raised(source, sema::error::ILLEGAL_SELF_PARAMETER));
}

TEST_CASE("A parameter's `impl Fn` can't name that parameter or a later one") {
    const auto params{GENERATE(as<std::string_view>{},
                               "h: impl Fn(i: usize): h",
                               "h: impl Fn(i: h): usize",
                               "h: impl Fn(i: @TypeOf(y)): usize, y: usize = 1")};
    CAPTURE(params);
    const auto run{helpers::analyze_rejected(
        fmt::format("const g = fn({}): usize {{ return 1; }};\n"
                    "const id = fn(i: usize): usize {{ return i; }};\n"
                    "pub const main = fn(): i32 {{ return @intCast(i32, g(id)); }};\n",
                    params))};
    CHECK(run.codes() == std::vector{sema::error::UNDECLARED_IDENTIFIER});
}

TEST_CASE("A function value may not write through more than its type gives it, nor give less") {
    CHECK(helpers::analyze_rejected(R"(
        const H = struct { f: fn(x: &i32): void };
        const put = fn(x: &mut i32): void { x = 9; };
        pub const main = fn(): i32 { let h: H = .{ .f = put }; _ = h; return 0; };
    )")
              .codes() == std::vector{sema::error::TYPE_MISMATCH});
    CHECK(helpers::analyze_rejected(R"(
        const k: i32 = 3;
        const get = fn(): &i32 { return &k; };
        const run = fn(f: fn(): &mut i32): void { let r = f(); r = 5; };
        pub const main = fn(): i32 { run(get); return k; };
    )")
              .codes() == std::vector{sema::error::TYPE_MISMATCH});
    CHECK(built_source(R"(
        const H = struct { f: fn(x: &mut i32): void };
        const see = fn(x: &i32): void { _ = x; };
        pub const main = fn(): i32 {
            let h: H = .{ .f = see };
            let mut n: i32 = 4;
            (h.f)(&mut n);
            return n;
        };
    )")
              .built);
}

TEST_CASE("A stored function value converts to a type that asks for more") {
    CHECK(built_source(R"(
        const see = fn(x: &i32): void { _ = x; };
        const both = fn(f: fn(x: &i32): void, d: dyn Fn(x: &i32): void): i32 {
            let g: fn(x: &mut i32): void = f;
            let h: dyn Fn(x: &mut i32): void = d;
            let mut n: i32 = 4;
            g(&mut n);
            h(&mut n);
            return n;
        };
        pub const main = fn(): i32 { return both(see, see); };
    )")
              .built);
    CHECK(helpers::analyze_rejected(R"(
        const put = fn(x: &mut i32): void { x = 9; };
        const use = fn(f: fn(x: &mut i32): void): void { let g: fn(x: &i32): void = f; _ = g; };
        pub const main = fn(): i32 { use(put); return 0; };
    )")
              .codes() == std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("A function value taken or given by another is held to what it is used for") {
    // `outer` calls what it takes with a `&mut i32`, which `inner` may ask less of
    const auto program{[](std::string_view outer, std::string_view wanted) {
        return fmt::format(
            "const outer = fn(f: fn(x: {}i32): void): void {{ _ = f; }};\n"
            "const run = fn(g: fn(f: fn(x: {}i32): void): void): void {{ _ = g; }};\n"
            "pub const main = fn(): i32 {{ run(outer); return 0; }};\n",
            outer,
            wanted);
    }};
    CHECK(built_source(program("&mut ", "&")).built);
    CHECK(helpers::analyze_rejected(program("&", "&mut ")).codes() ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("A C-variadic function can't be called for what only compile time has") {
    const std::string_view result{GENERATE(
        "comptime_float { return 1.5; }", "comptime_float { return; }", "type { return i32; }")};
    const std::string_view extra{GENERATE("", ", 1, 2")};
    INFO(result << extra);
    const auto run{helpers::analyze_rejected(
        fmt::format("const f = fn(n: i32, ...): {}; pub const g = fn(): void {{ _ = f(0{}); }};",
                    result,
                    extra))};
    CHECK(run.codes() == std::vector{sema::error::TYPE_MISMATCH});
    CHECK(fmt::format("{}", run.out().diagnostics).contains("can only run at runtime"));
}

TEST_CASE("A function type may name a runtime value only for its type") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): void {
            let n: i32 = 0;
            let f = fn(): if (true) void else 0 |n| {};
        };
    )",
                          sema::error::MUTABLE_TYPE_BINDING));
    CHECK(helpers::raised(R"(
        pub const main = fn(): void {
            let n: usize = 0;
            let f = fn(x: [n]i32): i32 { return x[0]; };
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A closure's signature can't call one that captures a runtime value") {
    const auto call{GENERATE("size()", "size(1, 2)")};
    INFO(call);
    CHECK(helpers::raised(fmt::format(R"(
        pub const f = fn(n: usize): usize {{
            let size = fn(): usize {{ return n; }};
            let g = fn(): [{}]u8 {{ return undefined; }};
            return g().len;
        }};
    )",
                                      call),
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("A callable behind a view that only reads has only to serve as the one asked for") {
    const auto program{[](std::string_view view, std::string_view has, std::string_view wants) {
        return fmt::format(R"(
        const call = fn(cb: {0}^fn(x: {1}i32): void): void {{ _ = cb; }};
        pub const main = fn(): void {{
            let f: fn(cb: {0}^fn(x: {2}i32): void): void = call;
            _ = f;
        }};
    )",
                           view,
                           has,
                           wants);
    }};
    const auto view{GENERATE(as<std::string_view>{}, "&", "^", "[]", "&&")};
    CAPTURE(view);
    helpers::expect_accepted(program(view, "&mut ", "&"));
    CHECK(helpers::raised(program(view, "&", "&mut "), sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(program("&mut ", "&mut ", "&"), sema::error::TYPE_MISMATCH));
}

TEST_CASE("A callable's pointer keeps its alignment in the function that gives it") {
    CHECK(helpers::raised(R"(
        const same = fn(p: ^align(1) fn(): void): ^align(1) fn(): void { return p; };
        pub const main = fn(): void {
            let f: fn(p: ^align(1) fn(): void): ^align(16) fn(): void = same;
            _ = f;
        };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A view of callables that only reads converts to one of callables that are given more") {
    const auto program{[](std::string_view view, std::string_view has, std::string_view wants) {
        return fmt::format(R"(
        pub const use = fn(fs: {0}fn(x: {1}i32): void): void {{
            let gs: {0}fn(x: {2}i32): void = fs;
            _ = gs;
        }};
    )",
                           view,
                           has,
                           wants);
    }};
    const auto view{GENERATE(as<std::string_view>{}, "[]", "&", "&^", "^^", "[]^")};
    CAPTURE(view);
    helpers::expect_accepted(program(view, "&", "&mut "));
    CHECK(helpers::raised(program(view, "&mut ", "&"), sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(program("[]mut ", "&", "&mut "), sema::error::TYPE_MISMATCH));
    // So does one known at compile time
    helpers::expect_accepted(R"(
        const read = fn(x: &i32): void { _ = x; };
        const ALL: []fn(x: &i32): void = &.{ read, read };
        const ASKED: []fn(x: &mut i32): void = ALL;
        pub const main = fn(): void { let mut n: i32 = 1; ASKED[1](&mut n); };
    )");
}

} // namespace ghoti::tests
