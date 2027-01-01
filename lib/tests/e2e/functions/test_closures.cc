#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A value-capturing closure is called directly and observes the captured value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut offset: i32 = 10;
            let add = fn(x: i32): i32 {
                return x + offset;
            };
            return add(5);
        };
    )") == 15);
}

TEST_CASE("A mutable-reference-capturing closure mutates the enclosing local") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut counter: i32 = 0;
            let bump = fn(): void {
                counter = counter + 1;
            };
            bump();
            bump();
            bump();
            return counter;
        };
    )") == 3);
}

TEST_CASE(
    "A capturing closure is passed to a dyn Fn(T): U generic parameter and called through it") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(comptime T: type, val: T, func: dyn Fn(x: T): T): T {
            return func(val);
        };

        pub const main = fn(): i32 {
            let mut offset: i32 = 7;
            let add_offset = fn(x: i32): i32 {
                return x + offset;
            };
            return apply(i32, 5, add_offset);
        };
    )") == 12);
}

TEST_CASE("A plain function still works when passed to a fn(T): U generic parameter") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(comptime T: type, val: T, func: fn(x: T): T): T {
            return func(val);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        pub const main = fn(): i32 {
            return apply(i32, 21, double_it);
        };
    )") == 42);
}

TEST_CASE("map over a slice with Ctx parameter") {
    SECTION("By mutable reference") {
        CHECK(helpers::compile_and_run(R"(
        const map = fn(comptime T: type, arr: []mut T, comptime Ctx: type, func: fn(x: T, c: Ctx): T, ctx: Ctx): void {
            for (arr) |&mut v| {
                v = func(v, ctx);
            }
        };

        const MyCtx = struct { offset: i32 };

        pub const main = fn(): i32 {
            let mut arr = [_]i32{1, 2, 3, 4};
            map(i32, arr[..], MyCtx, fn(x: i32, ctx: MyCtx): i32 {
                return x + ctx.offset;
            }, MyCtx{ .offset = 10 });
            return arr[0] + arr[1] + arr[2] + arr[3];
        };
    )") == 50);
    }

    SECTION("By mutable pointer") {
        CHECK(helpers::compile_and_run(R"(
        const map = fn(comptime T: type, arr: []mut T, comptime Ctx: type, func: fn(x: T, c: Ctx): T, ctx: Ctx): void {
            for (arr) |^mut v| {
                *v = func(*v, ctx);
            }
        };

        const MyCtx = struct { offset: i32 };

        pub const main = fn(): i32 {
            let mut arr = [_]i32{1, 2, 3, 4};
            map(i32, arr[..], MyCtx, fn(x: i32, ctx: MyCtx): i32 {
                return x + ctx.offset;
            }, MyCtx{ .offset = 10 });
            return arr[0] + arr[1] + arr[2] + arr[3];
        };
    )") == 50);
    }
}

TEST_CASE("map over a slice with a capturing closure, no explicit Ctx parameter needed") {
    CHECK(helpers::compile_and_run(R"(
        const map = fn(comptime T: type, arr: []mut T, func: dyn Fn(x: T): T): void {
            let mut i: usize = 0;
            while (i < arr.len) : (i += 1uz) {
                arr[i] = func(arr[i]);
            };
        };

        pub const main = fn(): i32 {
            let mut arr = [4]i32{1, 2, 3, 4};
            let offset: i32 = 10;
            map(i32, arr[..], fn(x: i32): i32 {
                return x + offset;
            });
            return arr[0] + arr[1] + arr[2] + arr[3];
        };
    )") == 50);
}

TEST_CASE("A closure owning its copies is called after its definition frame has exited") {
    CHECK(helpers::compile_and_run(R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            return fn(): i32 |mut n| {
                n = n + 5;
                return n;
            };
        };

        pub const main = fn(): i32 {
            let f = make_adder();
            return f();
        };
    )") == 15);
}

TEST_CASE("A closure that mutates a captured variable cannot be returned (e2e)") {
    helpers::expect_compile_error(R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            return fn(): i32 {
                n = n + 5;
                return n;
            };
        };

        pub const main = fn(): i32 {
            let f = make_adder();
            return f();
        };
    )");
}

TEST_CASE("A closure bound to a local before being returned still cannot escape (e2e)") {
    helpers::expect_compile_error(R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            const g = fn(): i32 {
                n = n + 5;
                return n;
            };
            return g;
        };

        pub const main = fn(): i32 {
            let f = make_adder();
            return f();
        };
    )");
}

TEST_CASE("A captured value forwarded through an intermediate function is read correctly") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut offset: i32 = 7;
            let middle = fn(): i32 {
                let inner = fn(x: i32): i32 {
                    return x + offset;
                };
                return inner(5);
            };
            return middle();
        };
    )") == 12);
}

TEST_CASE("A mutation forwarded through an intermediate function reaches the true owner") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            let middle = fn(): void {
                let inner = fn(): void {
                    n = n + 1;
                };
                inner();
                inner();
            };
            middle();
            return n;
        };
    )") == 2);
}

TEST_CASE("A capture is forwarded correctly through three levels of nesting") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 100;
            let level1 = fn(): i32 {
                let level2 = fn(): i32 {
                    let level3 = fn(): i32 {
                        return n;
                    };
                    return level3();
                };
                return level2();
            };
            return level1();
        };
    )") == 100);
}

TEST_CASE("An array can hold distinct non-capturing functions sharing one signature") {
    CHECK(helpers::compile_and_run(R"(
        const double_it = fn(x: i32): i32 {
            return x * 2;
        };
        const square_it = fn(x: i32): i32 {
            return x * x;
        };
        const negate_it = fn(x: i32): i32 {
            return -x;
        };

        pub const main = fn(): i32 {
            let fns = [3]fn(n: i32): i32{double_it, square_it, negate_it};
            return fns[0](3) + fns[1](3) + fns[2](3);
        };
    )") == 6 + 9 + -3);
}

TEST_CASE("A closure's .thunk can be called directly with its own environment") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut offset: i32 = 7;
            let add = fn(x: i32): i32 {
                return x + offset;
            };
            let thunk = add.thunk;
            return thunk(&mut add, 5);
        };
    )") == 12);
}

TEST_CASE("A closure's own address survives a round trip through an opaque pointer") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut offset: i32 = 7;
            let add = fn(x: i32): i32 {
                return x + offset;
            };
            let direct: usize = @intFromPtr(^mut add);
            let erased: ^mut opaque = @ptrCast(^mut opaque, ^mut add);
            let round_tripped: usize = @intFromPtr(erased);
            if (direct != round_tripped) {
                return -1;
            }
            return add(5);
        };
    )") == 12);
}

TEST_CASE("A top-level function recurses by calling its own name") {
    CHECK(helpers::compile_and_run(R"(
        const fact = fn(n: i32): i32 {
            if (n <= 1) {
                return 1;
            }
            return n * fact(n - 1);
        };

        pub const main = fn(): i32 {
            return fact(5);
        };
    )") == 120);
}

TEST_CASE("A local function recurses by calling its own name") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const fact = fn(n: i32): i32 {
                if (n <= 1) {
                    return 1;
                }
                return n * fact(n - 1);
            };
            return fact(5);
        };
    )") == 120);
}

TEST_CASE("A non-capturing function recurses by its own name") {
    CHECK(helpers::compile_and_run(R"(
        const fib = fn(n: i32): i32 {
            if (n <= 1) {
                return n;
            }
            return fib(n - 1) + fib(n - 2);
        };

        pub const main = fn(): i32 {
            return fib(10);
        };
    )") == 55);
}

TEST_CASE("A capturing closure recurses by its own name") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut calls: i32 = 0;
            let fact = fn(n: i32): i32 {
                calls = calls + 1;
                if (n <= 1) {
                    return 1;
                }
                return n * fact(n - 1);
            };
            let result = fact(5);
            return result + calls;
        };
    )") == 125);
}

TEST_CASE("A closure recurses by its own name, reading the captures it was made with") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut offset: i32 = 1;
            let fact = fn(n: i32): i32 |offset| {
                if (n <= 1) {
                    return offset;
                }
                return n * fact(n - 1);
            };
            offset = 2;
            return fact(5);
        };
    )") == 120);
}

TEST_CASE("A function taking a function pointer executes passed functions directly") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(func: ^fn(x: i32): i32, val: i32): i32 {
            return func(val);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        const square_it = fn(x: i32): i32 {
            return x * x;
        };

        pub const main = fn(): i32 {
            return apply(double_it, 5) + apply(square_it, 5);
        };
    )") == 10 + 25);
}

TEST_CASE("a capturing function literal can be called where it is written") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let offset: i32 = 10;
            let mut total: i32 = 1;
            let read = fn(x: i32): i32 { return x + offset; }(5);
            let bumped = fn(x: i32): i32 { total += x; return total; }(4);
            return read + bumped + total;
        };
    )") == 15 + 5 + 5);
}

TEST_CASE("a closure in a test block captures the test's locals") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "reads" {
            let a: i32 = 2;
            let c = fn(): i32 { return a; };
            @expect(c() == 2);
        }
        test "writes" {
            let mut a: i32 = 2;
            let c = fn(): i32 { a += 1; return a; };
            @expect(c() == 3);
            @expect(a == 3);
        }
    )") == 0);
}

TEST_CASE("a type first used inside a function doesn't make its methods closures") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { v: i32 };
        const run = fn(): i32 {
            let local: i32 = 40;
            let mut s: S = .{ .v = local };
            X.bump(&mut s);
            return s.v;
        };
        const X = struct {
            const two = fn(): i32 { return 2; };
            const bump = fn(s: &mut S): void {
                let by = two();
                s.v += by;
            };
        };
        pub const main = fn(): i32 { return run(); };
    )") == 42);
}

TEST_CASE("A closure reads and writes several captures at their own environment slots") {
    CHECK(helpers::compile_and_run(R"(
        const count_above = fn(xs: []i32, lim: i32): i32 {
            let mut n: i32 = 0;
            let check = fn(v: i32): void { if (v > lim) { n += 1; } };
            for (xs) |v| { check(v); }
            return n;
        };

        pub const main = fn(): i32 {
            let a = [_]i32{1, 5, 9, 12};
            return count_above(a[0..], 4);
        };
    )") == 3);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: i32 = 1;
            let b: i32 = 20;
            let mut hits: i32 = 0;
            let f = fn(n: i32): i32 { hits += 1; return n * b + a; };
            return f(2) + f(3) + hits;
        };
    )") == 41 + 61 + 2);
}

TEST_CASE("A closure reads its enclosing function's type aliases and constants uncaptured") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = i32;
            const k = 4;
            let base: T = 3;
            let f = fn(y: T): T { return y * k + base + @as(T, @sizeOf(T)); };
            return f(2);
        };
    )") == 15);
}

TEST_CASE("A closure captures parameters it never mutates, including a slice") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(xs: []i32, bias: i32): i32 {
            let mut acc: i32 = 0;
            let add = fn(i: usize): void { acc += xs[i] + bias; };
            for (0..xs.len) |i| { add(i); }
            return acc;
        };

        pub const main = fn(): i32 {
            let a = [_]i32{1, 2, 3};
            return sum(a[0..], 1);
        };
    )") == 9);
}

TEST_CASE("A closure inside a method captures `self` rather than its own environment") {
    CHECK(helpers::compile_and_run(R"(
        const Acc = struct {
            v: i32,
            const add_all = fn(&self, xs: []i32): i32 {
                let mut acc: i32 = 0;
                let add = fn(x: i32): void { acc += x + self.v; };
                for (xs) |x| { add(x); }
                return acc;
            };
        };

        pub const main = fn(): i32 {
            let a: Acc = .{ .v = 10 };
            let xs = [_]i32{1, 2, 3};
            return a.add_all(xs[0..]);
        };
    )") == 36);
}

TEST_CASE("A closure keeps writes to its own copies across calls") {
    CHECK(helpers::compile_and_run(R"(
        const counter = fn(start: i32, step: i32): auto {
            let mut cur: i32 = start;
            return fn(): i32 |mut cur| { cur += step; return cur; };
        };

        pub const main = fn(): i32 {
            let c = counter(0, 2);
            _ = c();
            _ = c();
            return c();
        };
    )") == 6);
}

TEST_CASE("Distinct closures sharing a signature each get their own generic instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const call = fn(g: impl Fn(n: i32): i32, v: i32): i32 { return g(v); };
        const call_auto = fn(g: auto, v: i32): i32 { return g(v); };

        pub const main = fn(): i32 {
            let a: i32 = 10;
            let b: i32 = 20;
            let x = call(fn(n: i32): i32 { return n + a; }, 1);
            let y = call(fn(n: i32): i32 { return n * b; }, 2);
            let z = call_auto(fn(n: i32): i32 { return n - a; }, 15);
            let w = call_auto(fn(n: i32): i32 { return n - b; }, 25);
            return x + y + z + w;
        };
    )") == 11 + 40 + 5 + 5);
}

TEST_CASE("A closure's inferred return type is its first `return`'s") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut k: i32 = 2;
            let f = fn(x: i32): auto {
                k += 1;
                if (x > 0) { return x * k; }
                return 0;
            };
            return f(3) + f(1);
        };
    )") == 13);
}

TEST_CASE("A listed copy takes the environment of a capturing generic it calls") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let k: i32 = 1;
            const g = fn(x: auto): auto { return x + k; };
            let h = fn(): i32 |g| { return g(2); };
            let borrowed = fn(): i32 { return g(4); };
            return h() * 10 + borrowed();
        };
    )") == 35);
}

TEST_CASE("A closure is called through a reference to it as it is by name") {
    const auto closure{GENERATE(as<std::string_view>{},
                                "fn(x: i32): i32 |v| { return x + v; }",
                                "fn(x: i32): i32 |&v| { return x + v; }",
                                "fn(x: auto): i32 |v| { return @as(i32, x) + v; }")};
    const auto [declared, call]{GENERATE(table<std::string_view, std::string_view>({
        {"", "let g = &c; return g(5);"},
        {"", "let g = &c; let h = fn(): i32 |&g| { return g(5); }; return h();"},
        {"", "let mut k = c; let g = &mut k; return g(5);"},
        {"const r = fn(f: auto): i32 { return f(5); };", "return r(&c);"},
        {"const r = fn(f: &auto): i32 { return f(5); };", "return r(&c);"},
        {"const r = fn(f: auto): i32 { let h = fn(): i32 |&f| { return f(5); }; return h(); };",
         "return r(&c);"},
    }))};
    CAPTURE(closure, declared, call);
    CHECK(helpers::compile_and_run(
              fmt::format("{}\npub const main = fn(): i32 {{ let v = 2i32; let c = {}; {} }};\n",
                          declared,
                          closure,
                          call)) == 7);
}

TEST_CASE("A call through a reference changes the closure's own copy of what it captured") {
    CHECK(helpers::compile_and_run(R"(
        const calls = fn(): i32 {
            let n = 0i32;
            let next = fn(): i32 |mut n| { n += 1; return n; };
            let g = &next;
            return g() * 100 + g() * 10 + next();
        };
        pub const main = fn(): i32 { comptime @assert(calls() == 123); return calls(); };
    )") == 123);
}

TEST_CASE("A call through a reference changes what the closure captured, at compile time too") {
    CHECK(helpers::compile_and_run(R"(
        const Held = fn(comptime F: type): type { return struct { f: F }; };
        const twice = fn(f: impl Fn(x: i32): i32): i32 { _ = f(5); return f(5); };
        const lend = fn(f: auto): i32 { let mut own = f; return twice(&mut own); };
        pub const main = fn(): i32 {
            comptime {
                let v = 2i32;
                let c = fn(x: i32): i32 |v| { return x + v; };
                let g = &c;
                @assert(g(5) == 7);
            }
            let mut n = 0i32;
            let add = fn(x: i32): i32 |&mut n| { n += x; return n; };
            let g = &add;
            let held: Held(@TypeOf(g)) = .{ .f = g };
            return twice(&add) + lend(add) + (held.f)(0) + n;
        };
    )") == 70);
}

TEST_CASE("A tuple or a pack is spread into a closure, however that is reached") {
    CHECK(helpers::compile_and_run(R"(
        const Holds = fn(comptime F: type): type { return struct { f: F }; };
        const via = fn(f: auto, args: auto...): i32 { return f(args...); };
        const sums = fn(k: i32): i32 {
            let t = .{ 3i32, 4i32 };
            let one = .{2i32};
            let plain = fn(a: i32, b: i32): i32 |k| { return a + b + k; };
            let any = fn(a: auto, b: auto): i32 |k| { return a + b + k; };
            let g = &plain;
            let ga = &any;
            let h: Holds(@TypeOf(plain)) = .{ .f = plain };
            return plain(t...) + any(t...) + ga(t...) - 8 + g(t...) + h.f(t...) + h.f(1, one...);
        };
        pub const main = fn(): i32 {
            let k = 1i32;
            let plain = fn(a: i32, b: i32): i32 |k| { return a + b + k; };
            let mut n = 0i32;
            let add = fn(a: i32, b: i32): void |&mut n| { n += a * b; };
            let pair = .{ 2i32, 5i32 };
            add(pair...);
            add(1, 1);
            if (n != 11) { return 1; }
            return sums(1) + via(plain, 3i32, 4i32) + via(&plain, 3i32, 4i32);
        };
    )") == 52);
}

TEST_CASE("A generic closure is held in a field, and called from there") {
    CHECK(helpers::compile_and_run(R"(
        const Holds = fn(comptime F: type): type { return struct { f: F, n: i32 }; };
        pub const main = fn(): i32 {
            let k = 1i32;
            let mut total = 0i32;
            let plus = fn(a: auto): i32 |k| { return @as(i32, @intCast(a)) + k; };
            let add = fn(a: auto): void |&mut total| { total += @as(i32, @intCast(a)); };
            let twice = fn(a: auto): i32 { return @as(i32, @intCast(a)) * 2; };
            let p: Holds(@TypeOf(plus)) = .{ .f = plus, .n = 1 };
            let a: Holds(@TypeOf(add)) = .{ .f = add, .n = 2 };
            let t: Holds(@TypeOf(twice)) = .{ .f = twice, .n = 3 };
            a.f(4u8);
            a.f(5i64);
            return p.f(5i32) + p.f(6u8) + t.f(7u16) + total + p.n + a.n + t.n;
        };
    )") == 42);
}

TEST_CASE("A call that spreads some arguments lends and defaults the others like any call") {
    CHECK(helpers::compile_and_run(R"(
        const plain = fn(x: &i32, y: i32, z: i32 = 3): i32 { return *x + y * z; };
        const calls = fn(): i32 {
            let k = 2i32;
            let held = fn(x: &i32, y: i32, z: i32 = 3): i32 |k| { return *x + y * z + k; };
            let v = 5i32;
            let one = .{ 1i32 };
            let two = .{ 1i32, 2i32 };
            return plain(v, one...) + plain(v, two...) + held(v, one...) + held(v, two...);
        };
        pub const main = fn(): i32 { comptime @assert(calls() == 34); return calls(); };
    )") == 34);
}

} // namespace ghoti::tests
