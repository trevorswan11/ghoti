#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A call may leave trailing defaulted arguments off") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32 = 10, c: i32 = 100): i32 {
            return a + b + c;
        };

        pub const main = fn(): i32 {
            if (add(1) != 111) { return 1; }
            if (add(1, 2) != 103) { return 2; }
            if (add(1, 2, 3) != 6) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A default may read the parameters before it, including other defaults") {
    CHECK(helpers::compile_and_run(R"(
        const area = fn(w: i32, h: i32 = w, scale: i32 = h * 2): i32 {
            return w * h * scale;
        };

        pub const main = fn(): i32 {
            return area(2) + area(2, 3) + area(1, 1, 1); // 16 + 36 + 1
        };
    )") == 53);
}

TEST_CASE("A default is evaluated again by every call that leaves it off") {
    CHECK(helpers::compile_and_run(R"(
        let mut counter: i32 = 0;
        const next = fn(): i32 {
            counter += 1;
            return counter;
        };
        const take = fn(n: i32 = next()): i32 { return n; };

        pub const main = fn(): i32 {
            let a = take();
            let b = take();
            let c = take(40);
            return a * 100 + b * 10 + c; // 1, 2, 40
        };
    )") == 160);
}

TEST_CASE("Methods, static members, and explicit `self` calls see defaults") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            value: i32,

            pub const bump = fn(&mut self, by: i32 = 1): void {
                self.value += by;
            };
            pub const get = fn(&self, offset: i32 = 0): i32 {
                return self.value + offset;
            };
            pub const make = fn(start: i32 = 5): Counter {
                return .{ .value = start };
            };
        };

        pub const main = fn(): i32 {
            let mut c = Counter.make();
            c.bump();
            c.bump(3);
            Counter.bump(&mut c);
            return Counter.get(&c) + c.get(100); // 10 + 110
        };
    )") == 120);
}

TEST_CASE("A type parameter may have a default") {
    CHECK(helpers::compile_and_run(R"(
        const width = fn(x: i32, comptime T: type = i64): usize {
            _ = x;
            return @sizeOf(T);
        };

        pub const main = fn(): i32 {
            return @intCast(i32, width(1) * 10 + width(1, u16)); // 80 + 2
        };
    )") == 82);
}

TEST_CASE("A generic function's defaults follow its type parameter") {
    CHECK(helpers::compile_and_run(R"(
        const scaled = fn(comptime T: type, x: T, by: T = 3): T {
            return x * by;
        };

        pub const main = fn(): i32 {
            const a: i64 = scaled(i64, 4);
            const b: u8 = scaled(u8, 2, 5);
            return @intCast(i32, a) + @intCast(i32, b); // 12 + 10
        };
    )") == 22);
}

TEST_CASE("Defaults fold at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32 = a + 1): i32 { return a + b; };
        const FOLDED = add(20);

        pub const main = fn(): i32 {
            comptime {
                @assert(add(1) == 3);
            }
            return FOLDED; // 41
        };
    )") == 41);
}

TEST_CASE("A local function, a void function, and a discarded parameter take defaults") {
    CHECK(helpers::compile_and_run(R"(
        let mut total: i32 = 0;
        const record = fn(n: i32 = 7): void { total += n; };
        const ignore = fn(a: i32, _: i32 = 9): i32 { return a; };

        pub const main = fn(): i32 {
            const twice = fn(x: i32, times: i32 = 2): i32 { return x * times; };
            record();
            record(3);
            return total + twice(4) + ignore(1); // 10 + 8 + 1
        };
    )") == 19);
}

TEST_CASE("A parameter pack after defaults takes only the arguments past them") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(base: i32 = 100, rest...): i32 {
            return base + @intCast(i32, rest.len);
        };

        pub const main = fn(): i32 {
            return count() - 100 + count(5) + count(1, 2, 3); // 0 + 5 + 3
        };
    )") == 8);
}

TEST_CASE("Defaults reach a call across modules") {
    CHECK(helpers::compile_and_run(R"(
            import "geo.gh" as geo;

            pub const main = fn(): i32 {
                return geo.scale(3) + geo.scale(3, 4); // 6 + 12
            };
        )",
                                   {
                                       helpers::mock_file{"geo.gh",
                                                          R"(
                pub const scale = fn(x: i32, by: i32 = 2): i32 { return x * by; };
            )",
                                                          "geo"},
                                   }) == 18);
}

TEST_CASE("A `const` alias of a function keeps its defaults") {
    CHECK(helpers::compile_and_run(R"(
            import "geo.gh" as geo;

            const double = geo.scale;
            const twice = double;

            pub const main = fn(): i32 {
                return double(3) + twice(4) + geo.times(5); // 6 + 8 + 10
            };
        )",
                                   {
                                       helpers::mock_file{"geo.gh",
                                                          R"(
                pub const scale = fn(x: i32, by: i32 = 2): i32 { return x * by; };
                pub const times = scale;
            )",
                                                          "geo"},
                                   }) == 24);
}

TEST_CASE("An interface's defaults reach concrete, generic, and `dyn` calls") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface {
            pub const scaled = fn(&self, by: i32 = 2, extra: i32 = 0): i32;
        };
        const Sq = struct { s: i32 };
        impl Shape for Sq {
            pub const scaled = fn(&self, by: i32, extra: i32): i32 {
                return self.s * by + extra;
            };
        }
        const Rect = struct { w: i32 };
        impl Shape for Rect {
            pub const scaled = fn(&self, by: i32, extra: i32): i32 {
                return self.w * by + extra;
            };
        }

        const through_dyn = fn(s: &dyn Shape): i32 { return s.scaled(); };
        const through_bound = fn(s: &impl Shape): i32 { return s.scaled(3); };

        pub const main = fn(): i32 {
            let sq = Sq{ .s = 5 };
            let r = Rect{ .w = 7 };
            let direct = sq.scaled() + r.scaled(1, 1); // 10 + 8
            return direct + through_dyn(&sq) + through_bound(&r); // 18 + 10 + 21
        };
    )") == 49);
}

TEST_CASE("A function value leaves its declaration's defaults behind") {
    helpers::expect_compile_error(R"(
        const add = fn(a: i32, b: i32 = 1): i32 { return a + b; };

        pub const main = fn(): i32 {
            let f = add;
            return f(1);
        };
    )");
}

TEST_CASE("Too few arguments for the parameters without defaults is still an error") {
    helpers::expect_compile_error(R"(
        const add = fn(a: i32, b: i32, c: i32 = 1): i32 { return a + b + c; };
        pub const main = fn(): i32 { return add(1); };
    )");
}

TEST_CASE("A type constructor may leave its defaulted arguments off (#869)") {
    CHECK(helpers::compile_and_run(R"(
        const Vec = fn(comptime T: type, comptime n: usize = 4): type { return struct { xs: [n]T }; };
        const Buf = fn(comptime T: type, comptime n: usize = @sizeOf(T)): type {
            return struct { xs: [n]T };
        };
        pub const main = fn(): i32 {
            comptime @assert(Vec(u8) == Vec(u8, 4));
            comptime @assert(Buf(u32) == Buf(u32, 4));
            const v = Vec(i16){ .xs = .{ 1, 2, 3, 4 } };
            return @intCast(v.xs.len + Buf(u16){ .xs = .{ 1, 2 } }.xs.len);
        };
    )") == 4 + 2);
}

TEST_CASE("A method of a type constructor's instance may leave its defaults off") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime K: type): type {
            return struct {
                x: K,
                const Self = @This();
                pub const make = fn(seed: u64 = 7, extra: builtin.Option(K) = .none): Self {
                    return .{ .x = @intCast(K, seed) + extra.unwrap_or(0) };
                };
                pub const plain = fn(seed: u64 = 1): u64 { return seed; };
                pub const get = fn(&self, add: K = 1): K { return self.x + add; };
            };
        };
        pub const main = fn(): i32 {
            const B = Box(u32);
            let b = B.make();
            if (b.x != 7 or B.make(2).x != 2 or B.make(2, .some(3)).x != 5) { return 1; }
            if (B.plain() != 1 or b.get() != 8 or b.get(3) != 10) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A default of the wrong type is an error even with no call leaving it off") {
    helpers::expect_compile_error(R"(
        const add = fn(a: i32, b: i32 = true): i32 { return a + b; };
        pub const main = fn(): i32 { return add(1, 2); };
    )");
}

TEST_CASE("A wrong number of arguments says how many may be written") {
    constexpr std::string_view DECLS{R"(
        const f = fn(a: i32, b: i32 = 2): i32 { return a + b; };
        const g = fn(a: i32, b: i32 = 2, c: i32 = 3): i32 { return a + b + c; };
        const pick = fn(comptime T: type, x: T, y: T = 7): T { return x + y; };
        const all = fn(a: i32, b: i32 = 1, rest...): i32 { return a + b; };
        const one = fn(a: i32): i32 { return a; };
        const S = struct { k: i32, pub const m = fn(&self, a: i32, b: i32 = 1): i32 { return a + b; }; };
        const I = interface { pub const n = fn(&self, a: i32): i32; };
        impl I for S { pub const n = fn(&self, a: i32): i32 { return a; }; }
    )"};
    const auto [call, message]{GENERATE(table<std::string_view, std::string_view>({
        {"f()", "Expected 1 or 2 arguments, found 0"},
        {"f(1, 2, 3)", "Expected 1 or 2 arguments, found 3"},
        {"g()", "Expected 1 to 3 arguments, found 0"},
        {"pick(i32)", "Expected 2 or 3 arguments, found 1"},
        {"all()", "Expected at least 1 argument, found 0"},
        {"one()", "Expected 1 argument, found 0"},
        {"s.m()", "Expected 1 or 2 arguments, found 0"},
        {"S.m(&s)", "Expected 1 or 2 arguments, found 0"},
        {"d.n()", "Expected 1 argument, found 0"},
    }))};
    CAPTURE(call);
    const auto found{helpers::analysis_diagnostics(fmt::format(
        "{}\npub const main = fn(): i32 {{ let s: S = .{{ .k = 1 }}; let d: &dyn I = &s;"
        " _ = d; return {}; }};",
        DECLS,
        call))};
    REQUIRE(found.errors.size() == 1);
    CHECK(UNWRAP(found.errors[0].get_message()) == message);
}

TEST_CASE("A default that runs code does so for each kind of function") {
    constexpr std::string_view TWICE{R"(
        const twice = fn(n: i32): i32 { return n * 2; };
        const f = fn(a: i32, b: i32 = twice(a)): i32 { return a + b; };
        const each = gen fn(a: i32, b: i32 = twice(a)): i32 { yield a; yield b; };
        const I = interface { pub const m = fn(&self, a: i32, b: i32 = twice(a)): i32; };
        const S = struct {
            k: i32,
            pub const own = fn(&self, a: i32, b: i32 = twice(a) + self.k): i32 { return a + b; };
        };
        impl I for S { pub const m = fn(&self, a: i32, b: i32): i32 { return self.k + a + b; }; }
        const bound = fn(s: &impl I): i32 { return s.m(2); };
        const F = f;
    )"};
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"return f(2);", 6},
        {"return F(2);", 6},
        {"const N: i32 = f(2); return N;", 6},
        {"let mut it = each(2); return it.next()! + it.next()!;", 6},
        {"let s: S = .{ .k = 3 }; return s.own(2);", 9},
        {"let s: S = .{ .k = 3 }; return s.m(2);", 9},
        {"let s: S = .{ .k = 3 }; return bound(&s);", 9},
        {"let s: S = .{ .k = 3 }; let d: &dyn I = &s; return d.m(2);", 9},
        {"const g = fn(a: i32, b: i32 = twice(a)): i32 { return a + b; }; return g(2);", 6},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(
              fmt::format("{}\npub const main = fn(): i32 {{ {} }};", TWICE, body)) == gives);
}

TEST_CASE("A result may borrow from an argument by way of a default") {
    constexpr std::string_view PICK{R"(
        const pick = fn(a: &i32, b: &i32 = a): &i32 { _ = a; return b; };
        const rest = fn(xs: []i32, ys: []i32 = xs[1..]): []i32 { return ys; };
    )"};
    CHECK(helpers::compile_and_run(std::string{PICK} + R"(
        pub const main = fn(): i32 {
            let x: i32 = 7;
            let xs = [_]i32{ 1, 2 };
            return pick(&x) * 10 + rest(xs[..])[0];
        };
    )") == 72);
    const std::string_view out{
        GENERATE("const out = fn(): &i32 { let x: i32 = 7; return pick(&x); };",
                 "const out = fn(): []i32 { let xs = [_]i32{ 1, 2 }; return rest(xs[..]); };")};
    CAPTURE(out);
    CHECK(helpers::raised(
        fmt::format("{}\n{}\npub const main = fn(): i32 {{ _ = out(); return 0; }};", PICK, out),
        sema::error::BORROW_OUTLIVED));
}

} // namespace ghoti::tests
