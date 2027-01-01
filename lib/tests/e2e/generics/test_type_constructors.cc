#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/string.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("A generic `union` type constructor is usable as a return type") {
    CHECK(helpers::compile_and_run(R"(
        const Result = fn(comptime T: type, comptime E: type): type {
            return union(enum) { ok: T, err: E };
        };

        const IntOr = Result(i32, i32);

        const parse = fn(ok: bool): IntOr {
            if (ok) { return .{ .ok = 40 }; }
            return .{ .err = 1 };
        };

        pub const main = fn(): i32 {
            let a: IntOr = parse(true);
            let b: IntOr = parse(false);
            let mut acc: i32 = 0;
            match (a) { .ok => { acc = acc + a.ok; }, .err => { acc = acc + 100; } }
            match (b) { .ok => { acc = acc + 100; }, .err => { acc = acc + b.err; } }
            return acc;
        };
    )") == 41);
}

TEST_CASE("A `fn(comptime T: type): type` returning an existing scalar type is usable as a value") {
    CHECK(helpers::compile_and_run(R"(
        const Ident = fn(comptime T: type): type { return T; };

        pub const main = fn(): i32 {
            if (Ident(u8) == u8) { return 42; }
            return 0;
        };
    )") == 42);
}

TEST_CASE("A `fn(comptime T: type): type` with an early-return branch over `comptime_int`") {
    CHECK(helpers::compile_and_run(R"(
        const Log2Int = fn(comptime T: type): type {
            if (T == comptime_int) return comptime_int;
            return u8;
        };

        pub const main = fn(): i32 {
            if (Log2Int(comptime_int) == comptime_int and Log2Int(i32) == u8) { return 42; }
            return 0;
        };
    )") == 42);
}

TEST_CASE("A later parameter and the return type depend on an earlier parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(a: auto, b: @TypeOf(a)): @TypeOf(b) {
            return a + b;
        };

        pub const main = fn(): i32 {
            let x: i32 = 7;
            return pick(x, 2);
        };
    )") == 9);
}

TEST_CASE("A return type that reads a runtime parameter's element or field keeps the call") {
    const auto spelled{GENERATE(
        as<std::string_view>{}, "@TypeOf(mem[0])", "@TypeOf(mem.ptr[0])", "@TypeOf(*mem.ptr)")};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        let mut calls: i32 = 0;
        const first = fn(mem: []auto): {0} {{
            calls += 1;
            return mem[0];
        }};
        const first_u8 = fn(mem: []u8): {0} {{
            calls += 1;
            return mem[0];
        }};
        pub const main = fn(): i32 {{
            let buf = [_]u8{{ 5, 6 }};
            let x = first(buf[0..2]) + first_u8(buf[0..2]);
            return calls * 100 + @as(i32, x);
        }};
    )",
                                               spelled)) == 210);
}

TEST_CASE("A type-constructor return type over a runtime parameter's element type keeps the call") {
    CHECK(helpers::compile_and_run(R"(
        const Opt = fn(comptime T: type): type { return union(enum) { some: T, none: void }; };
        let mut calls: i32 = 0;
        const grow = fn(mem: []mut auto): Opt([]mut @TypeOf(mem[0])) {
            calls += 1;
            return .{ .some = mem };
        };
        pub const main = fn(): i32 {
            let mut backing = [_]u8{ 5, 6 };
            let s: []mut u8 = backing[..];
            let n: i32 = match (grow(s)) {
                .some(|v|) => @as(i32, v[1]),
                .none => 0,
            };
            return calls * 10 + n;
        };
    )") == 16);
}

TEST_CASE("Instantiations over a mutable and a constant slice are distinct types") {
    const auto             order{GENERATE(0, 1)};
    const std::string_view read{"_ = read(.{ .v = x });"};
    const std::string_view write{"write(.{ .v = x });"};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Opt = fn(comptime T: type): type {{ return struct {{ v: T }}; }};
        const read = fn(o: Opt([]u8)): usize {{ return o.v.len; }};
        const write = fn(o: Opt([]mut u8)): void {{ o.v[0] = 9; }};
        pub const main = fn(): i32 {{
            let mut backing = [_]u8{{ 1, 2 }};
            let x: []mut u8 = backing[..];
            {}
            {}
            return @as(i32, x[0]) + @intCast(i32, read(.{{ .v = x }}));
        }};
    )",
                                               order == 0 ? read : write,
                                               order == 0 ? write : read)) == 9 + 2);
}

TEST_CASE("A later parameter's type is a type-constructor call over an earlier parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };

        const unbox = fn(a: auto, b: Box(@TypeOf(a))): i32 {
            return b.val;
        };

        pub const main = fn(): i32 {
            let x: i32 = 0;
            let boxed: Box(i32) = .{ .val = 9 };
            return unbox(x, boxed);
        };
    )") == 9);
}

TEST_CASE("A type-constructor return type may name a member of a `comptime type` parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        const Backend = struct {
            const T = i32;
            const bias = 2;
        };

        const make = fn(comptime B: type, x: B.T): Box(B.T) {
            return .{ .val = x + B.bias };
        };

        pub const main = fn(): i32 {
            let boxed = make(Backend, 7);
            if (@TypeOf(boxed.val) != i32) { return 0; }
            return boxed.val;
        };
    )") == 9);

    helpers::expect_compile_error(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        const Backend = struct { const bias = 2; };
        const make = fn(comptime B: type): Box(B.bias) { return undefined; };

        pub const main = fn(): i32 {
            _ = make(Backend);
            return 0;
        };
    )");
}

TEST_CASE("The return type may also be a type-constructor call over an earlier parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };

        const rewrap = fn(a: auto, b: Box(@TypeOf(a))): @TypeOf(b) {
            return b;
        };

        pub const main = fn(): i32 {
            let x: i32 = 0;
            let boxed: Box(i32) = .{ .val = 9 };
            let out = rewrap(x, boxed);
            return out.val;
        };
    )") == 9);
}

TEST_CASE("Two structurally distinct instantiations of a generic `struct` constructor") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };

        const BoxI = Box(i32);
        const BoxF = Box(f64);

        pub const main = fn(): i32 {
            let a: BoxI = .{ .val = 5 };
            let b: BoxF = .{ .val = 2.5 };
            return a.val + @intFromFloat(i32, b.val);
        };
    )") == 7);
}

TEST_CASE("Two instantiations of a generic `union` constructor, matched independently") {
    CHECK(helpers::compile_and_run(R"(
        const Option = fn(comptime T: type): type { return union(enum) { some: T, none: void }; };

        const OptI = Option(i32);
        const OptB = Option(u8);

        pub const main = fn(): i32 {
            let x: OptI = .{ .some = 30 };
            let y: OptB = .{ .some = @as(u8, 12) };
            let mut acc: i32 = 0;
            match (x) { .some => { acc = acc + x.some; }, .none => {} }
            match (y) { .some => { acc = acc + @as(i32, y.some); }, .none => {} }
            return acc;
        };
    )") == 42);
}

TEST_CASE("Repeated same-argument instantiation shares one type") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };

        const B1 = Box(i32);
        const B2 = Box(i32);

        const relay = fn(b: B1): B2 { return b; };

        pub const main = fn(): i32 {
            let a: B1 = .{ .val = 20 };
            let b: B2 = relay(.{ .val = 22 });
            return a.val + b.val;
        };
    )") == 42);
}

TEST_CASE("A zero-parameter `fn(): type` that builds a fresh struct") {
    CHECK(helpers::compile_and_run(R"(
        const MakePoint = fn(): type { return struct { x: i32, y: i32 }; };
        const Point = MakePoint();

        pub const main = fn(): i32 {
            let p: Point = .{ .x = 3, .y = 4 };
            return p.x + p.y;
        };
    )") == 7);
}

TEST_CASE("A zero-parameter `fn(): type` that builds a fresh union") {
    CHECK(helpers::compile_and_run(R"(
        const MakeCell = fn(): type { return union(enum) { i: i32, f: f32 }; };
        const Cell = MakeCell();

        pub const main = fn(): i32 {
            let c: Cell = .{ .i = 99 };
            match (c) { .i => { return c.i; }, .f => { return 0; } }
        };
    )") == 99);
}

TEST_CASE("A `fn(bool): type` that selects between existing named types") {
    CHECK(helpers::compile_and_run(R"(
        const Wide = struct { a: i64, b: i64 };
        const Narrow = struct { a: i32 };

        const pick = fn(wide: bool): type {
            if (wide) { return Wide; }
            return Narrow;
        };

        const Chosen = pick(true);

        pub const main = fn(): i32 {
            let v: Chosen = .{ .a = 3, .b = 4 };
            return @intCast(i32, v.a + v.b);
        };
    )") == 7);
}

TEST_CASE("@sizeOf / @alignOf resolve a `fn(bool): type` alias selecting a primitive") {
    CHECK(helpers::compile_and_run(R"(
        const choose = fn(wide: bool): type {
            if (wide) { return i64; }
            return i32;
        };
        const T = choose(true);
        const U = choose(false);

        pub const main = fn(): i32 {
            return @intCast(i32, @sizeOf(T)) + @intCast(i32, @alignOf(T))
                 + @intCast(i32, @sizeOf(U)) + @intCast(i32, @alignOf(U));
        };
    )") == 8 + 8 + 4 + 4);
}

TEST_CASE("A single generic type constructor instantiation with a member function") {
    CHECK(helpers::compile_and_run(R"(
        const Vec = fn(comptime T: type): type {
            return struct {
                item: T,
                const make = fn(v: T): @This() { return .{ .item = v }; };
            };
        };

        pub const main = fn(): i32 {
            let a = Vec(i32).make(41);
            return a.item + 1;
        };
    )") == 42);
}

TEST_CASE("Two instantiations of a generic type constructor do not alias their methods") {
    CHECK(helpers::compile_and_run(R"(
        const Vec = fn(comptime T: type): type {
            return struct {
                item: T,
                const make    = fn(v: T): @This() { return .{ .item = v }; };
                const doubled = fn(^self): T { return self.item + self.item; };
            };
        };

        const VI = Vec(i32);
        const VL = Vec(i64);

        pub const main = fn(): i32 {
            let a = VI.make(3);
            let b = VL.make(7);
            return @intCast(i32, a.doubled()) + @intCast(i32, b.doubled());   // 6 + 14
        };
    )") == 20);
}

TEST_CASE("Static members of distinct type constructor instances keep their own signatures") {
    SECTION("At module scope") {
        CHECK(helpers::compile_and_run(R"(
        const Wrap = fn(comptime T: type): type {
            return struct { pub const id = fn(a: T): T { return a; }; };
        };
        const A = Wrap(i64);
        const B = Wrap(u8);

        pub const main = fn(): i32 {
            let a: i64 = A.id(-5);
            let b: u8 = B.id(250);
            return @intCast(a + @as(i64, b));
        };
    )") == 245);
    }

    SECTION("Through a local alias in a generic function") {
        CHECK(helpers::compile_and_run(R"(
        const Wrap = fn(comptime T: type): type {
            return struct { pub const id = fn(a: T): T { return a; }; };
        };
        const check = fn(comptime T: type, x: T): bool {
            const W = Wrap(T);
            return W.id(x) == x;
        };

        pub const main = fn(): i32 {
            if (!check(u64, 5)) { return 1; }
            if (!check(i64, -5)) { return 2; }
            return 0;
        };
    )") == 0);
    }
}

TEST_CASE("Type constructor members call static siblings by bare name and through `@This()`") {
    CHECK(helpers::compile_and_run(R"(
        const Wrap = fn(comptime T: type): type {
            return struct {
                v: T,
                pub const id   = fn(a: T): T { return a; };
                pub const make = fn(a: T): @This() { return .{ .v = a }; };
                pub const bare = fn(a: T): T { return id(a) + 1; };
                pub const via  = fn(a: T): T { return @This().make(a).v + @This().id(a); };
                pub const get  = fn(^self): T { return id(self.v); };
            };
        };

        pub const main = fn(): i32 {
            if (Wrap(u64).bare(5) != 6) { return 1; }
            if (Wrap(i64).bare(-5) != -4) { return 2; }
            if (Wrap(u8).via(3) != 6) { return 3; }
            const w: Wrap(i32) = .{ .v = 7 };
            if (w.get() != 7) { return 4; }
            return 0;
        };
    )") == 0);

    // A non-generic constructor called inline, with no alias to register its members
    CHECK(helpers::compile_and_run(R"(
        const Make = fn(): type {
            return struct {
                pub const id  = fn(a: i32): i32 { return a; };
                pub const id2 = fn(a: i32): i32 { return id(a) + 1; };
            };
        };

        pub const main = fn(): i32 {
            return Make().id2(41);
        };
    )") == 42);
}

TEST_CASE("A non-generic `fn(): type` result with member functions") {
    CHECK(helpers::compile_and_run(R"(
        const Make = fn(): type {
            return struct {
                item: i32,
                const of      = fn(v: i32): @This() { return .{ .item = v }; };
                const doubled = fn(^self): i32 { return self.item + self.item; };
            };
        };
        const M = Make();

        pub const main = fn(): i32 {
            let a = M.of(21);
            return a.doubled();
        };
    )") == 42);
}

TEST_CASE("Type constructor members with `&mut self` and sibling-method calls") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                const make  = fn(x: T): @This() { return .{ .v = x }; };
                const get   = fn(^self): T { return self.v; };
                const bump  = fn(&mut self, by: T): void { self.v = self.v + by; };
                const twice = fn(^self): T { return self.get() + self.get(); };
            };
        };
        const BI = Box(i32);

        pub const main = fn(): i32 {
            let mut b = BI.make(10);
            b.bump(5);
            return b.twice();   // (10 + 5) * 2
        };
    )") == 30);
}

TEST_CASE("A cross-module non-generic `fn(): type` with member functions") {
    constexpr std::string_view LIB{R"(
        pub const Make = fn(): type {
            return struct {
                item: i32,
                pub const of      = fn(v: i32): @This() { return .{ .item = v }; };
                pub const doubled = fn(^self): i32 { return self.item + self.item; };
            };
        };
    )"};
    const auto                 exit_code{helpers::compile_and_run(
        R"(
            import "lib.gh" as lib;
            const M = lib.Make();
            pub const main = fn(): i32 {
                let a = M.of(21);
                return a.doubled();
            };
        )",
        {helpers::mock_file{"lib.gh", LIB, "lib"}})};
    CHECK(exit_code == 42);
}

TEST_CASE("A cross-module generic type constructor, two instantiations, methods distinct") {
    constexpr std::string_view VEC{R"(
        pub const Vec = fn(comptime T: type): type {
            return struct {
                item: T,
                pub const make    = fn(v: T): @This() { return .{ .item = v }; };
                pub const doubled = fn(^self): T { return self.item + self.item; };
            };
        };
    )"};
    const auto                 exit_code{helpers::compile_and_run(
        R"(
            import "vec.gh" as v;
            const VI = v.Vec(i32);
            const VL = v.Vec(i64);
            pub const main = fn(): i32 {
                let a = VI.make(3);
                let b = VL.make(7);
                return @intCast(i32, a.doubled()) + @intCast(i32, b.doubled());   // 6 + 14
            };
        )",
        {helpers::mock_file{"vec.gh", VEC, "v"}})};
    CHECK(exit_code == 20);
}

TEST_CASE("Two instantiations of the same constructor passed to another generic") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const boxSize = fn(comptime B: type): i32 { return @intCast(i32, @sizeOf(B)); };

        pub const main = fn(): i32 {
            return boxSize(Box(i32)) * 10 + boxSize(Box(i64));   // 4*10 + 8
        };
    )") == 48);
}

TEST_CASE("A generic type constructor without member functions still resolves") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };

        pub const main = fn(): i32 {
            let p: Pair(i32, i32) = .{ .a = 4, .b = 3 };
            return p.a + p.b;
        };
    )") == 7);
}

TEST_CASE("A type constructor's members read its `comptime` value parameters") {
    SECTION("a scalar `comptime` parameter") {
        CHECK(helpers::compile_and_run(R"(
            const Box = fn(comptime T: type, comptime tag: i32): type {
                return struct {
                    val: T,
                    pub const tagged = fn(&self): i32 { return self.val + tag; };
                };
            };

            const B = Box(i32, 100);

            pub const main = fn(): i32 {
                let mut b: B = .{ .val = 5 };
                return b.tagged();
            };
        )") == 105);
    }

    SECTION("a `comptime` function-value parameter") {
        CHECK(helpers::compile_and_run(R"(
            const dbl = fn(x: i32): i32 { return x * 2; };

            const Wrap = fn(comptime T: type, comptime f: fn(x: i32): i32): type {
                return struct {
                    val: T,
                    pub const apply = fn(&self): i32 { return f(self.val); };
                };
            };

            const W = Wrap(i32, dbl);

            pub const main = fn(): i32 {
                let mut w: W = .{ .val = 21 };
                return w.apply();
            };
        )") == 42);
    }

    SECTION("a local function as a `comptime` function-value parameter") {
        CHECK(helpers::compile_and_run(R"(
            const Wrap = fn(comptime T: type, comptime f: fn(x: i32): i32): type {
                return struct {
                    val: T,
                    pub const apply = fn(&self): i32 { return f(self.val); };
                };
            };

            pub const main = fn(): i32 {
                const dbl = fn(x: i32): i32 { return x * 2; };
                const W = Wrap(i32, dbl);
                let mut w: W = .{ .val = 21 };
                return w.apply();
            };
        )") == 42);
    }

    SECTION("two instantiations keep distinct comptime values") {
        CHECK(helpers::compile_and_run(R"(
            const Box = fn(comptime T: type, comptime tag: i32): type {
                return struct {
                    val: T,
                    pub const tagged = fn(&self): i32 { return self.val + tag; };
                };
            };

            const B10 = Box(i32, 10);
            const B20 = Box(i32, 20);

            pub const main = fn(): i32 {
                let mut a: B10 = .{ .val = 1 };
                let mut b: B20 = .{ .val = 1 };
                return a.tagged() + b.tagged();
            };
        )") == 11 + 21);
    }
}

TEST_CASE("A parameterized `impl` targeting a `@Struct`-built generic type constructor "
          "attaches its members") {
    CHECK(helpers::compile_and_run(R"(
        const Point = fn(comptime T: type, comptime default_z: T): type {
            return @Struct(&.{
                .{ .name = "x", .@"type" = T },
                .{ .name = "y", .@"type" = T },
                .{ .name = "z", .@"type" = T, .default_value = .some(@ptrCast(^opaque, ^default_z)) },
            });
        };

        impl(T: type, comptime default_z: T) Point(T, default_z) {
            pub const sum = fn(self): i32 { return self.x + self.y + self.z; };
        }

        pub const main = fn(): i32 {
            let a: Point(i32, 1) = .{ .x = 2, .y = 9 };
            let b: Point(i32, 7) = .{ .x = 2, .y = 9 };
            return a.sum() + b.sum();   // (2+9+1) + (2+9+7)
        };
    )") == 12 + 18);
}

TEST_CASE("A type constructor member sizes a local `[n]T` from a `comptime` parameter") {
    SECTION("the array length folds from the constructor's `comptime` binding") {
        CHECK(helpers::compile_and_run(R"(
            const Vec = fn(comptime n: usize): type {
                return struct {
                    head: i32,
                    const probe = fn(&self): i32 {
                        let mut buf: [n]i32 = undefined;
                        let b0: i32 = buf[0];
                        return b0 - b0 + self.head + @intCast(i32, n);
                    };
                };
            };

            pub const main = fn(): i32 {
                let mut v: Vec(9) = .{ .head = 33 };
                return v.probe();
            };
        )") == 42);
    }

    SECTION("a `[n]T` local is writable and reads back what was stored") {
        CHECK(helpers::compile_and_run(R"(
            const Vec = fn(comptime n: usize): type {
                return struct {
                    head: i32,
                    const sum = fn(&self): i32 {
                        let mut buf: [n]i32 = undefined;
                        let mut i: usize = 0;
                        while (i < n) { buf[i] = @intCast(i32, i) * 2; i = i + 1; }
                        let mut acc: i32 = 0;
                        let mut j: usize = 0;
                        while (j < n) { acc = acc + buf[j]; j = j + 1; }
                        return acc + self.head;
                    };
                };
            };

            pub const main = fn(): i32 {
                let mut v: Vec(5) = .{ .head = 3 };
                return v.sum();   // (0+2+4+6+8) + 3
            };
        )") == 23);
    }

    SECTION("two instantiations keep independent array lengths") {
        CHECK(helpers::compile_and_run(R"(
            const Vec = fn(comptime n: usize): type {
                return struct {
                    pad: i32,
                    const fill = fn(&self): i32 {
                        let mut buf: [n]i32 = undefined;
                        let mut i: usize = 0;
                        while (i < n) : (i += 1) { buf[i] = @intCast(i32, i); }
                        let mut acc: i32 = 0;
                        let mut j: usize = 0;
                        while (j < n) : (j += 1) { acc = acc + buf[j]; }
                        return acc;
                    };
                };
            };

            pub const main = fn(): i32 {
                let mut a: Vec(3) = .{ .pad = 0 };
                let mut b: Vec(5) = .{ .pad = 0 };
                return a.fill() + b.fill();   // (0+1+2) + (0+1+2+3+4)
            };
        )") == 3 + 10);
    }
}

TEST_CASE("A plain generic fn sizes a local `[n]T` from a `comptime` parameter") {
    CHECK(helpers::compile_and_run(R"(
        const probe = fn(comptime n: usize, head: i32): i32 {
            let mut buf: [n]i32 = undefined;
            let mut i: usize = 0;
            while (i < n) { buf[i] = @intCast(i32, i) * 2; i = i + 1; }
            let mut acc: i32 = 0;
            let mut j: usize = 0;
            while (j < n) { acc = acc + buf[j]; j = j + 1; }
            return acc + head + @intCast(i32, n);
        };

        pub const main = fn(): i32 { return probe(5, 3); };   // (0+2+4+6+8) + 3 + 5
    )") == 28);
}

TEST_CASE("A generic union's own inline method still works after an explicit qualified "
          "constructor call, even when the type also has `impl(T) Trait for Ctor(T)` blocks") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = fn(comptime T: type): type {
            return union(enum) {
                some: T,
                none: void,

                pub const of = fn(val: T): @This() { return .{ .some = val }; };

                pub const unwrap_or = fn(&self, default: T): T {
                    return match (self) {
                        .some(|s|) => s,
                        .none => default,
                    };
                };
            };
        };

        impl(T: type) builtin.Unwrappable for Option(T) {
            const Output = T;
            const Residual = void;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? T, void) {
                return match (self) {
                    .some(|&mut? v|) => .{ .@"continue" = v },
                    .none => .{ .@"break" = {} },
                };
            };
        }
        impl(T: type) builtin.Rewrappable for Option(T) {
            const Residual = void;
            pub const from_residual = fn(_: void): @This() { return .{ .none = {} }; };
        }

        test "explicit qualified ctor call + own inline method" {
            let mut a: Option(u8) = Option(u8).of(5u8);
            @expect(a.unwrap_or(0) == 5);
        }
    )") == 0);
}

TEST_CASE("an `if comptime` arm that returns leaves the rest of the body unchecked") {
    CHECK(helpers::compile_and_run(R"(
        const child = fn(comptime T: type): type {
            const info = @typeInfo(T);
            if comptime (info == .pointer) { return info.pointer.child; }
            @assert(info == .int, "expects an integer or a pointer to one");
            return T;
        };
        const pick = fn(comptime T: type): i32 {
            if comptime (T == i32) { return 1; }
            @assert(T == bool, "nope");
            return 2;
        };
        pub const main = fn(): i32 {
            return @intCast(@sizeOf(child(^i64)) + @sizeOf(child(u8))) + pick(i32) + pick(bool);
        };
    )") == 8 + 1 + 1 + 2);
    // The assertion still holds where it's reached
    CHECK(helpers::raised(R"(
        const pick = fn(comptime T: type): i32 {
            if comptime (T == i32) { return 1; }
            @assert(T == bool, "nope");
            return 2;
        };
        pub const main = fn(): i32 { return pick(u8); };
    )",
                          sema::error::STATIC_ASSERTION_FAILED));
}

TEST_CASE("a type constructor reached through an alias or a module folds in a comparison") {
    CHECK(helpers::compile_and_run_tests(R"(
            import "boxes.gh" as boxes;
            const Box = fn(comptime T: type): type { return struct { v: T }; };
            const Alias = Box;
            test "compare" {
                @expect(Alias(u8) == Alias(u8));
                @expect(boxes.Box(u8) == boxes.Box(u8));
                @expect(boxes.Alias(u8) == boxes.Alias(u8));
            }
        )",
                                         {helpers::mock_file{"boxes.gh",
                                                             R"(
            pub const Box = fn(comptime T: type): type { return struct { v: T }; };
            pub const Alias = Box;
        )",
                                                             "boxes"}}) == 0);
}

namespace {

// Whether analyzing `src` reports `code`
[[nodiscard]] auto type_check_raises(std::string_view src, sema::error code) -> bool {
    const auto found{helpers::analysis_diagnostics(src)};
    return std::ranges::any_of(found.errors, [&](const auto& d) { return d.get_error() == code; });
}

constexpr std::string_view REJECTING_CTOR{R"(
        const Log2Int = fn(comptime T: type): type {
            return match comptime (@typeInfo(T)) {
                .comptime_int => comptime_int,
                .int(|info|) => blk: {
                    const bits: u16 = @typeInfo(T).int.bits;
                    const log2_bits = if (bits <= 1) 1 else 16 - @clz(bits - 1);
                    break :blk @Int(.unsigned, log2_bits);
                },
                _ => @compileError("Log2Int requires an integer argument type, got " ++ @typeName(T)),
            };
        };)"};

[[nodiscard]] auto with_rejecting_ctor(std::string_view body) -> std::string {
    return std::string{REJECTING_CTOR} + std::string{body};
}

} // namespace

TEST_CASE("distinct instances of one type constructor are distinct types") {
    CHECK(type_check_raises(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        pub const main = fn(): i32 {
            let a: Box(u8) = .{ .v = 1 };
            let b: Box(u16) = a;
            return @as(i32, b.v);
        };
    )",
                            sema::error::TYPE_MISMATCH));
    CHECK(type_check_raises(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const f = fn(b: Box(u16)): i32 { return @as(i32, b.v); };
        pub const main = fn(): i32 {
            let a: Box(u8) = .{ .v = 1 };
            return f(a);
        };
    )",
                            sema::error::TYPE_MISMATCH));
    // The same instance reached twice is still one type
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const f = fn(b: Box(u16)): i32 { return @as(i32, b.v); };
        pub const main = fn(): i32 {
            let a: Box(u16) = .{ .v = 3 };
            let b: Box(u16) = a;
            return f(b);
        };
    )") == 3);
}

TEST_CASE("distinct type constructor instances compare unequal") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const A = Box(u8);
        const B = Box(u16);
        const differ: bool = Box(u8) != Box(u16);
        comptime {
            @assert(Box(u8) != Box(u16));
            @assert(Box(u8) == Box(u8));
            @assert(A != B);
            @assert(differ);
        }
        test "compare" {
            @expect(Box(u8) != Box(u16));
            @expect(Box(u8) == Box(u8));
            comptime { @assert(Box(u8) != Box(u16)); }
            if comptime (Box(u8) == Box(u16)) { @expect(false); }
        }
    )") == 0);
}

TEST_CASE("type constructor instances are named after their arguments") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Arr = fn(comptime T: type, comptime n: usize): type { return struct { items: [n]T }; };
        pub const main = fn(): i32 {
            // Box(u8) / Arr(i32, 4) / Box(Box(bool))
            return @intCast(@typeName(Box(u8)).len + @typeName(Arr(i32, 4)).len +
                            @typeName(Box(Box(bool))).len);
        };
    )") == 7 + 11 + 14);
}

TEST_CASE("a type constructor member's signature may name its own constructor") {
    // The member instantiates another instance while this one is still resolving its members
    CHECK(helpers::compile_and_run(R"(
        const Pair = fn(comptime T: type): type {
            return union(enum) {
                one: T,
                none: void,
                pub const of = fn(v: T): @This() { return .{ .one = v }; };
                pub const widen = fn(&self): Pair(i64) {
                    return match (self) {
                        .one(|v|) => Pair(i64).of(@as(i64, v)),
                        .none => .{ .none = {} },
                    };
                };
            };
        };
        pub const main = fn(): i32 {
            let a: Pair(u8) = .of(200);
            let b: Pair(i64) = a.widen();
            let c = Pair(i64).of(5).widen();
            let x = match (b) { .one(|v|) => v - 190, .none => 99 };
            let y = match (c) { .one(|v|) => v, .none => 99 };
            return @intCast(x + y);
        };
    )") == 15);
    // A dependent return type naming the constructor with the member's own deduced type
    CHECK(helpers::compile_and_run(R"(
        const ret = fn(comptime T: type): type {
            const info = @typeInfo(T);
            if comptime (info == .pointer) { return ret(info.pointer.child); }
            if comptime (info == .reference) { return ret(info.reference.child); }
            return info.function.return_type;
        };
        const Res = fn(comptime T: type, comptime E: type): type {
            return union(enum) {
                ok: T,
                err: E,
                pub const of = fn(val: T): @This() { return .{ .ok = val }; };
                pub const map = fn(&self, func: impl Fn(val: T): auto)
                    : Res(ret(@TypeOf(func)), E) {
                    return match (self) {
                        .ok(|happy|) => .{ .ok = func(happy) },
                        .err(|sad|) => .{ .err = sad },
                    };
                };
            };
        };
        pub const main = fn(): i32 {
            let first: Res(u32, bool) = .of(4);
            let a: Res(i32, bool) = .of(3);
            let b: Res(i64, bool) = a.map(fn(v: i32): i64 { return @as(i64, v) * 2; });
            let c: Res(u8, bool) = first.map(fn(v: u32): u8 { return @intCast(v + 1); });
            let x = match (b) { .ok(|v|) => v, .err => 99 };
            let y = match (c) { .ok(|v|) => v, .err => 99 };
            return @as(i32, @intCast(x)) + @as(i32, y);
        };
    )") == 11);
}

TEST_CASE("a generic type constructor member is instantiated per enclosing instance") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                pub const apply = fn(&self, func: impl Fn(x: i32): auto): auto {
                    return @as(i64, func(7)) + @as(i64, self.v);
                };
                pub const make = fn(func: impl Fn(x: i32): auto): @This() {
                    return .{ .v = @intCast(func(7)) };
                };
            };
        };
        const twice = fn(x: i32): i32 { return x * 2; };
        pub const main = fn(): i32 {
            let a: Box(u8) = .{ .v = 1 };
            let b: Box(i64) = .{ .v = 100 };
            let c = Box(u8).make(twice);
            let d: Box(i64) = Box(i64).make(twice);
            return @intCast(a.apply(twice) + b.apply(twice) + @as(i64, c.v) + d.v);
        };
    )") == 15 + 114 + 14 + 14);
    // Same-named generic members of unrelated constructors in different modules
    CHECK(helpers::compile_and_run(R"(
            import "other.gh" as other;
            const Box = fn(comptime T: type): type {
                return struct {
                    v: T,
                    pub const map = fn(&self, func: impl Fn(x: T): auto): auto { return func(self.v); };
                };
            };
            const inc = fn(x: i32): i32 { return x + 1; };
            pub const main = fn(): i32 {
                let a: Box(i32) = .{ .v = 1 };
                let b: other.Wrap(i32) = .{ .w = 10 };
                return a.map(inc) + b.map(inc);
            };
        )",
                                   {helpers::mock_file{"other.gh",
                                                       R"(
            pub const Wrap = fn(comptime T: type): type {
                return struct {
                    pub w: T,
                    pub const map = fn(&self, func: impl Fn(x: T): auto): auto { return func(self.w) * 2; };
                };
            };
        )",
                                                       "other"}}) == 2 + 22);
}

TEST_CASE("a type nested in a ctor instance reads the instance's members") {
    SECTION("`Self` names the instance, not the nested type that reads it") {
        CHECK(helpers::compile_and_run(R"(
        const Outer = fn(comptime T: type): type {
            return struct {
                x: T,
                const Self = @This();
                pub const Iter = struct {
                    o: ^Self,
                    pub const get = fn(&self): T { return self.o.x; };
                };
                pub const iter = fn(&self): Iter { return .{ .o = ^self }; };
            };
        };
        pub const main = fn(): i32 {
            let a: Outer(u32) = .{ .x = 5 };
            let b: Outer(u8) = .{ .x = 7 };
            return @intCast(i32, a.iter().get()) + @intCast(i32, b.iter().get());
        };
    )") == 12);
    }

    SECTION("A sibling constant, two levels down, and from a nested union's method") {
        CHECK(helpers::compile_and_run(R"(
        const Outer = fn(comptime T: type): type {
            return struct {
                v: T,
                const Self = @This();
                const width = @sizeOf(T);
                pub const Mid = struct {
                    pub const Inner = struct {
                        pub const size = fn(): usize { return @sizeOf(Self) + width; };
                    };
                };
                pub const Tag = union(enum) {
                    a: u8,
                    pub const width_of = fn(&self): usize { return width; };
                };
            };
        };
        pub const main = fn(): i32 {
            let t: Outer(u16).Tag = .{ .a = 1 };
            return @intCast(i32, Outer(u64).Mid.Inner.size() + Outer(u32).Mid.Inner.size() +
                t.width_of());
        };
    )") == 16 + 8 + 2);
    }
}

TEST_CASE("a type nested in a parameterized impl reads the impl's members") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Box(T) {
            const width = @sizeOf(T);
            pub const Iter = struct {
                pub const size = fn(): usize { return width; };
                pub const Inner = struct {
                    pub const twice = fn(): usize { return 2 * width; };
                };
            };
        }
        pub const main = fn(): i32 {
            return @intCast(i32, Box(u8).Iter.size() + Box(u64).Iter.size() +
                Box(u16).Iter.Inner.twice());
        };
    )") == 1 + 8 + 4);
    // An impl over a structural target has no instance type, so the impl tells them apart
    CHECK(helpers::compile_and_run(R"(
        const Len = interface { pub const len_of = fn(&self): usize; };
        impl(T: type) Len for []T {
            pub const len_of = fn(&self): usize {
                const Cursor = struct {
                    pub const step = fn(): usize { return @sizeOf(T); };
                };
                return Cursor.step() * self.len;
            };
        }
        pub const main = fn(): i32 {
            let a: []u8 = "abc";
            let w: [2]u32 = .{ 1, 2 };
            let b: []u32 = w[0..];
            return @intCast(i32, a.len_of() + b.len_of());
        };
    )") == 3 + 8);
}

TEST_CASE("a type nested in a ctor instance is one per instance") {
    helpers::expect_accepted(R"(
        const Outer = fn(comptime T: type): type {
            return struct {
                x: T,
                pub const Iter = struct { y: u8 };
                pub const Uses = struct { y: T };
            };
        };
        comptime {
            if (Outer(u32).Iter == Outer(u64).Iter) @compileError("shared nested type");
            if (Outer(u32).Iter != Outer(u32).Iter) @compileError("split nested type");
            if (Outer(u32).Uses == Outer(u64).Uses) @compileError("shared capturing type");
        }
    )");
    // Same-named methods of each instance's nested type get their own symbols
    CHECK(helpers::compile_and_run(R"(
        const Outer = fn(comptime T: type): type {
            return struct {
                pub const Iter = struct {
                    pub const size = fn(): usize { return @sizeOf(T); };
                };
                pub const Drain = struct {
                    pub const size = fn(): usize { return 2 * @sizeOf(T); };
                };
            };
        };
        pub const main = fn(): i32 {
            return @intCast(i32, Outer(u8).Iter.size() + Outer(u32).Iter.size() +
                Outer(u8).Drain.size());
        };
    )") == 1 + 4 + 2);
}

TEST_CASE("a folded generic member call sees its own instance's `@This()`") {
    // Instantiating `eq` for a second instance must not leak into a later folded call
    CHECK(helpers::compile_and_run(R"(
        const Opt = fn(comptime T: type): type {
            return union(enum) {
                some: T,
                none: void,
                pub const eq = fn(&self, val: auto): bool {
                    if comptime (@This() == @TypeOf(val)) {
                        return true;
                    } else @compileError("wrong instance");
                };
            };
        };
        pub const main = fn(): i32 {
            let mut x: Opt(i32) = .{ .some = 1 };
            let mut y: Opt(u8) = .{ .some = 1 };
            _ = x.eq(x);
            _ = y.eq(y);
            let a: Opt(i32) = .{ .none = {} };
            let b: Opt(i32) = .{ .none = {} };
            if (!a.eq(b)) { return 0; }
            return 42;
        };
    )") == 42);
}

TEST_CASE("a folded call types an untyped literal argument as the runtime call does") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                pub const is_untyped = fn(&self, val: auto): bool {
                    return @TypeOf(val) == comptime_int;
                };
            };
        };
        const is_untyped_float = fn(val: auto): bool { return @TypeOf(val) == comptime_float; };
        pub const main = fn(): i32 {
            let b: Box(u8) = .{ .v = 1 };
            let mut out: i32 = 0;
            if (!!b.is_untyped(3)) { out += 1; }
            if (b.is_untyped(3)) { out += 2; }
            if comptime (is_untyped_float(0.5)) { out += 4; }
            return out;
        };
    )") == 7);
}

// A generic's own signature is resolved once with its `comptime T` unbound. A ctor that rejects
// that stand-in must wait for each instantiation instead of failing the declaration

TEST_CASE("a return type may instantiate a ctor that rejects an unbound `comptime T`") {
    CHECK(helpers::compile_and_run(with_rejecting_ctor(R"(
        const log2_int = fn(comptime T: type, x: T): Log2Int(T) {
            const info = @typeInfo(T);
            if comptime (info != .int or info.int.signedness != .unsigned)
            @compileError("log2_int requires an unsigned integer, got " ++ @typeName(T));
            @assert(x != 0);
            return @intCast(Log2Int(T), info.int.bits - 1 - @clz(x));
        };
        pub const main = fn(): i32 {
            let mut v: u64 = 1024;
            let mut w: u8 = 3;
            return @as(i32, log2_int(u64, v)) + @as(i32, log2_int(u8, w));
        };
    )")) == 10 + 1);
}

TEST_CASE("a parameter type may instantiate a ctor that rejects an unbound `comptime T`") {
    CHECK(helpers::compile_and_run(with_rejecting_ctor(R"(
        const shift = fn(comptime T: type, x: T, amount: Log2Int(T)): T { return x << amount; };
        pub const main = fn(): i32 {
            let mut v: u32 = 3;
            let mut s: u5 = 4;
            return @intCast(i32, shift(u32, v, s));
        };
    )")) == 48);
}

TEST_CASE("a never-called generic whose signature rejects its unbound `T` still compiles") {
    CHECK(helpers::compile_and_run(with_rejecting_ctor(R"(
        const unused = fn(comptime T: type, amount: Log2Int(T)): Log2Int(T) { return amount; };
        pub const main = fn(): i32 { return 7; };
    )")) == 7);
}

TEST_CASE("a rejecting ctor in a generic signature still reports a bad instantiation") {
    SECTION("through the return type") {
        const auto res{helpers::resolve_diags(with_rejecting_ctor(R"(
            const ret = fn(comptime T: type, x: T): Log2Int(T) { _ = x; return 0; };
            pub const main = fn(): i32 { let mut f: f32 = 1.0; _ = ret(f32, f); return 0; };
        )"))};
        CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
    }
    SECTION("through a parameter type") {
        const auto res{helpers::resolve_diags(with_rejecting_ctor(R"(
            const par = fn(comptime T: type, s: Log2Int(T)): u8 { return @as(u8, s); };
            pub const main = fn(): i32 { let mut f: f32 = 1.0; _ = par(f32, f); return 0; };
        )"))};
        CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
    }
    SECTION("through an argument that doesn't fit the instantiated parameter") {
        const auto res{helpers::type_check_diags(with_rejecting_ctor(R"(
            const par = fn(comptime T: type, s: Log2Int(T)): u8 { return @as(u8, s); };
            pub const main = fn(): i32 { let mut wide: u8 = 5; _ = par(u8, wide); return 0; };
        )"))};
        CHECK(res.has_code(sema::error::TYPE_MISMATCH));
    }
    SECTION("outside a generic signature, `type` itself is still rejected") {
        const auto res{helpers::resolve_diags(with_rejecting_ctor("const Bad = Log2Int(type);"))};
        CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
    }
}

TEST_CASE("a rejecting ctor from another module works in a generic signature") {
    const std::string lib{
        "pub " + std::string{stdx::string::substr(REJECTING_CTOR, REJECTING_CTOR.find("const"))}};
    const std::vector imports{helpers::mock_file{"lib.gh", lib, "lib"}};

    SECTION("qualified as a parameter type") {
        CHECK(helpers::compile_and_run(R"(
            import "lib.gh" as lib;
            const shift = fn(comptime T: type, x: T, s: lib.Log2Int(T)): T { return x << s; };
            pub const main = fn(): i32 {
                let mut v: u32 = 3;
                let mut s: u5 = 2;
                return @intCast(i32, shift(u32, v, s));
            };
        )",
                                       imports) == 12);
    }
    SECTION("through an alias as a return type") {
        CHECK(helpers::compile_and_run(R"(
            import "lib.gh" as lib;
            const Log2Int = lib.Log2Int;
            const lg = fn(comptime T: type, x: T): Log2Int(T) {
                return @intCast(Log2Int(T), @bitSizeOf(T) - 1 - @clz(x));
            };
            pub const main = fn(): i32 { let mut v: u32 = 64; return @as(i32, lg(u32, v)); };
        )",
                                       imports) == 6);
    }
    SECTION("a bad instantiation still fails") {
        const auto res{helpers::type_check_diags(R"(
            import "lib.gh" as lib;
            const Log2Int = lib.Log2Int;
            const lg = fn(comptime T: type, x: T): Log2Int(T) { _ = x; return 0; };
            pub const main = fn(): i32 { let mut f: f32 = 1.0; _ = lg(f32, f); return 0; };
        )",
                                                 imports)};
        CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
    }
}

TEST_CASE("an instance stored as undefined resolves its fields for its storage (#787)") {
    CHECK(helpers::compile_and_run(R"(
        const B = fn(comptime T: type): type { return struct { v: T }; };
        let mut global: B(u32) = undefined;
        pub const main = fn(): i32 {
            let r: B(u8) = undefined;
            _ = r;
            let copy = &r;
            _ = copy;
            let mut m: B(u16) = undefined;
            _ = m;
            let many: [2]B(i8) = undefined;
            _ = many;
            let maybe: builtin.Option(B(u64)) = undefined;
            _ = maybe;
            _ = global;
            global = .{ .v = 42 };
            return @intCast(global.v);
        };
    )") == 42);
}

TEST_CASE("A generic method of a ctor instance reads the instance's own constants (#1063)") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                const plain: usize = @sizeOf(T);
                pub const get_plain = fn(): usize { return plain; };
                pub const by_fn = fn(h: impl Fn(i: usize): usize): usize { return h(plain); };
                pub const by_comptime = fn(comptime k: usize): usize { return plain + k; };
                pub const by_auto = fn(x: auto): usize { return plain + x; };
            };
        };
        const id = fn(i: usize): usize { return i; };
        pub const main = fn(): i32 {
            const a = Box(u16).by_fn(id);
            const b = Box(u32).get_plain() + Box(u32).by_fn(id);
            const c = Box(u64).by_comptime(1) + Box(u8).by_auto(@as(usize, 2));
            return @intCast(i32, a * 30 + b * 3 + c);
        };
    )") == 96);
}

TEST_CASE("A type constructor is named by a member of the type it makes") {
    CHECK(helpers::compile_and_run(R"(
        const Wrap = fn(comptime T: type): type {
            return struct {
                x: T,
                pub const Again = Wrap;
                pub const get = fn(&self): &T { return &self.x; };
            };
        };
        pub const main = fn(): i32 {
            let w: Wrap(i32) = .{ .x = 4 };
            let v: Wrap(i32).Again(u8) = .{ .x = 3 };
            return w.get() + @as(i32, v.get());
        };
    )") == 7);
}

TEST_CASE("An arm a known condition skips may name a type nothing else makes") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const pick = fn(comptime n: i32): i32 {
            match (n) {
                0 => {},
                _ => { let b: Box(u16) = .{ .v = 1 }; return b.v; },
            }
            return 5;
        };
        pub const main = fn(): i32 {
            if (false) {
                let b: Box(u8) = .{ .v = 1 };
                let c = Box(u32){ .v = 2 };
                return b.v + @as(Box(u64), .{ .v = 3 }).v + c.v;
            }
            return pick(0);
        };
    )") == 5);
}

TEST_CASE("An arm a known condition skips may name a type that can't be made there") {
    const auto use{GENERATE("let y: IntOf(T) = x; return y;",
                            "return same(IntOf(T), x);",
                            "return @intCast(i32, @sizeOf(IntOf(T)));")};
    INFO(use);
    const auto program{[&](std::string_view condition) {
        return fmt::format(R"(
            const IntOf = fn(comptime T: type): type {{
                if (T == i32) return T;
                @compileError("not an int");
            }};
            const same = fn(comptime T: type, x: T): T {{ return x; }};
            const f = fn(comptime T: type, x: T): i32 {{
                if ({}) {{ {} }}
                _ = x;
                return 20;
            }};
            pub const main = fn(): i32 {{ return f(i8, 1) + f(i32, 4); }};
        )",
                           condition,
                           use);
    }};
    CHECK(helpers::compile_and_run(program("T == i32")) == 24);
    CHECK(helpers::raised(program("T != bool"), sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("A skipped arm of a recursion may name a type past its end") {
    CHECK(helpers::compile_and_run(R"(
        const Nest = fn(comptime n: i32): type {
            if (n == 0) return struct { v: i32 };
            return struct { rest: Nest(n - 1), v: i32 };
        };
        const depth = fn(comptime n: i32, comptime T: type): i32 {
            if (n > 0) { return 1 + depth(n - 1, Nest(n - 1)); }
            return 0;
        };
        pub const main = fn(): i32 {
            let late: Nest(5) = undefined;
            _ = late;
            return depth(4, u8);
        };
    )") == 4);
}

} // namespace ghoti::tests
