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

TEST_CASE("What a default makes lasts until the call returns") {
    constexpr std::string_view TRACKED{R"(
        let mut log: i32 = 0;
        const T = struct { d: i32 };
        impl builtin.Drop for T {
            pub const drop = fn(&mut self): void { log = log * 10 + self.d; self.d = 0; };
        }
        const make = fn(d: i32): T { return .{ .d = d }; };
        const f = fn(a: i32, t: &T = &make(2)): i32 { log = log * 10 + a; return t.d; };
        const own = fn(t: T, p: &T = &t): i32 { return p.d; };
        const two = fn(a: &T = &make(3), b: &T = &make(4)): i32 { return a.d * 10 + b.d; };
    )"};
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"return f(1);", 2},
        {"_ = f(1); return log;", 12},
        {"_ = f(1, &make(2)); return log;", 12},
        {"return own(make(5));", 5},
        {"return two();", 34},
        {"_ = two(); return log;", 43},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(
              fmt::format("{}\npub const main = fn(): i32 {{ {} }};", TRACKED, body)) == gives);
}

TEST_CASE("A borrow of what a default made doesn't leave the call") {
    constexpr std::string_view LENDS{R"(
        const T = struct { d: i32, pub const at = fn(&self): &i32 { return &self.d; }; };
        const make = fn(d: i32): T { return .{ .d = d }; };
        const given = fn(t: &T = &make(4)): &T { return t; };
        const own = fn(t: T, p: &T = &t): &T { return p; };
        const inner = fn(n: &i32 = make(4).at()): &i32 { return n; };
        const SIX: T = .{ .d = 6 };
        const fixed = fn(t: &T = &SIX): &T { return t; };
        const items = fn(xs: []i32 = &.{ 1, 7 }): []i32 { return xs; };
        const literal = fn(t: &T = &T{ .d = 6 }): &T { return t; };
        const reads = fn(t: &T = &make(4)): i32 { return t.d; };
    )"};
    const auto                 source{[&](std::string_view body) {
        return fmt::format("{}\npub const main = fn(): i32 {{ {} }};", LENDS, body);
    }};
    const std::string_view     body{GENERATE("let r = given(); return r.d;",
                                             "return given().d;",
                                             "return own(make(5)).d;",
                                             "let n = inner(); return *n;",
                                             "let r = literal(); return r.d;")};
    CAPTURE(body);
    CHECK(helpers::raised(source(body), sema::error::BORROW_OUTLIVED));
    // One written out lasts as long as its statement, and what is known at compile time for good
    CHECK(helpers::compile_and_run(source("return given(&make(4)).d;")) == 4);
    CHECK(helpers::compile_and_run(source("let r = fixed(); return r.d;")) == 6);
    CHECK(helpers::compile_and_run(source("let r = items(); return r[1];")) == 7);
    CHECK(helpers::compile_and_run(source("return reads();")) == 4);
}

TEST_CASE("A pattern's default settles before one that runs code reads it") {
    constexpr std::string_view SOURCE{R"(
        const id = fn(n: i32): i32 { return n; };
        const or3 = fn(o: builtin.Option(auto) = .some(3)): i32 { return o.unwrap_or(9); };
        const g = fn(a: builtin.Option(auto) = .none, b: i32 = id(5)): i32 {
            return a.unwrap_or(1) * 10 + b;
        };
        pub const main = fn(): i32 { return g() + g(.some(2)) + or3(); };
    )"};
    CHECK(helpers::compile_and_run(SOURCE) == 43);
}

TEST_CASE("An interface's defaults run code for an impl, a bound and a `dyn`") {
    constexpr std::string_view DECLS{R"(
        const twice = fn(n: i32): i32 { return n * 2; };
        let mut log: i32 = 0;
        const T = struct { d: i32 };
        impl builtin.Drop for T {
            pub const drop = fn(&mut self): void { log = log * 10 + self.d; };
        }
        const make = fn(d: i32): T { return .{ .d = d }; };
        const I = interface {
            pub const m = fn(&self, a: i32, b: i32 = twice(a), c: i32 = 1): i32;
            pub const own = fn(&self, a: i32, b: i32 = self.m(a)): i32 { return a + b; };
            pub const t = fn(&self, a: i32, t: &T = &make(4)): i32;
            pub const grow = fn(&mut self, by: i32 = twice(2)): void;
        };
        const S = struct { k: i32 };
        impl I for S {
            pub const m = fn(&self, a: i32, b: i32, c: i32): i32 { return self.k + a + b * c; };
            pub const t = fn(&self, a: i32, t: &T): i32 { log = log * 10 + a; return t.d; };
            pub const grow = fn(&mut self, by: i32): void { self.k += by; };
        }
        const J = interface : I {};
        impl J for S {}
        const bound = fn(s: &impl I): i32 { return s.m(2); };
        const folded = fn(): i32 {
            let s: S = .{ .k = 3 };
            let d: &dyn I = &s;
            return d.m(2);
        };
        const FOLDED: i32 = folded();
    )"};
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"return s.m(2);", 9},
        {"return I.m(&s, 2);", 9},
        {"return bound(&s);", 9},
        {"let d: &dyn I = &s; return d.m(2);", 9},
        {"let d: &dyn J = &s; return d.m(2);", 9},
        {"return FOLDED;", 9},
        {"return s.own(2);", 11},
        {"let d: &dyn I = &s; return d.own(2);", 11},
        {"_ = s.t(1); return log;", 14},
        {"let d: &dyn I = &s; let n = d.t(1); return log * 10 + n;", 144},
        {"s.grow(); return s.k;", 7},
        {"{ let d: &mut dyn I = &mut s; d.grow(); } return s.k;", 7},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}\npub const main = fn(): i32 {{ let mut s: S = .{{ .k = 3 }}; _ = &mut s; {} }};",
              DECLS,
              body)) == gives);
}

TEST_CASE("A closure's defaults read what it captured") {
    const auto [body, gives]{GENERATE(table<std::string_view, u32>({
        {"let f = fn(a: i32, b: i32 = k): i32 |k| { return a + b; }; return f(1) * 10 + f(1, 2);",
         63},
        {"let f = fn(a: i32, b: i32 = 7): i32 |k| { return a + b + k; }; return f(1);", 13},
        {"let f = fn(a: auto, b: i32 = twice(k)): i32 |k| { _ = a; return b; }; return f(1u8);",
         10},
        {"const f = fn(a: i32, b: i32 = twice(a)): i32 { return a + b; }; return f(3);", 9},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(
              fmt::format("const twice = fn(n: i32): i32 {{ return n * 2; }};\n"
                          "pub const main = fn(): i32 {{ let mut k: i32 = 5; _ = &mut k; {} }};",
                          body)) == gives);
}

TEST_CASE("A wrong default is reported where it is written, and by no made-up name") {
    helpers::expect_diagnostics("const f = fn(a: i32, b: i32 = true): i32 { return a + b; };\n"
                                "pub const main = fn(): i32 { return f(1, 2); };\n",
                                sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 30UZ}});

    const auto argument{helpers::analysis_diagnostics(
        "const f = fn(a: i32, b: i32 = 1 + 1): i32 { return a + b; };\n"
        "pub const main = fn(): i32 { return f(true); };\n")};
    REQUIRE(argument.errors.size() == 1);
    CHECK(UNWRAP(argument.errors[0].get_message()).contains("in call to 'f' ("));
}

namespace {

// Each `T` adds its digit to a log as it is dropped
constexpr std::string_view LOGGED{R"(
let mut LOG: i32 = 0;
const T = struct { d: i32 };
impl builtin.Drop for T { pub const drop = fn(&mut self): void { LOG = LOG * 10 + self.d; }; }
const make = fn(d: i32): T { return .{ .d = d }; };
const id = fn(n: i32): i32 { LOG = LOG * 10 + n; return n; };
const may = fn(b: bool): builtin.Option(i32) { return if (b) .some(3) else .none; };
@[move_only, must_release] const Lease = struct { n: i32 };
const lease = fn(): Lease { return .{ .n = 1 }; };
)"};

} // namespace

TEST_CASE("A default's own value is dropped once, by what takes it") {
    const auto call{GENERATE(as<std::string_view>{},
                             "const f = fn(t: T = make(2)): void { _ = &t; };",
                             "const f = fn(t: &T = &make(2)): void { _ = t; };",
                             "const P = struct { t: T }; "
                             "const f = fn(p: P = .{ .t = make(2) }): void { _ = &p; };",
                             "const f = fn(comptime U: type = u8, t: T = make(2)): void "
                             "{ _ = @sizeOf(U); _ = &t; };")};
    CAPTURE(call);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}{}\npub const main = fn(): i32 {{ f(); return LOG; }};\n", LOGGED, call)) == 2);
}

TEST_CASE("A default is checked as the body of the function that has it is") {
    const auto [declared, expected]{GENERATE(table<std::string_view, sema::error>({
        {"const f = fn(a: T, b: T = move a): void { _ = &a; _ = &b; };",
         sema::error::READ_OF_UNDEFINED},
        {"const f = fn(a: T, b: T = a): void { _ = &a; _ = &b; };", sema::error::MOVE_ONLY_COPY},
        {"const f = fn(a: &T, b: T = *a): void { _ = a; _ = &b; };", sema::error::MOVE_ONLY_COPY},
        {"const f = fn(a: T, n: i32 = blk: { let t = make(1); let u = move t; let v = move t; "
         "break :blk u.d + v.d; }): void { _ = &a; _ = n; };",
         sema::error::READ_OF_UNDEFINED},
        {"const f = fn(a: T, l: &Lease = &lease()): void { _ = &a; _ = l; };",
         sema::error::UNRELEASED_VALUE},
        {"const f = fn(a: T, n: i32 = may(false)?): builtin.Option(i32) "
         "{ _ = &a; return .some(n); };",
         sema::error::UNWRAP_RETURN_TYPE_MISMATCH},
    }))};
    CAPTURE(declared);
    CHECK(helpers::raised(
        fmt::format("{}{}\npub const main = fn(): i32 {{ _ = f(make(1)); return 0; }};\n",
                    LOGGED,
                    declared),
        expected));
}

TEST_CASE("What a default lends of a parameter or of its own ends with the call") {
    const auto declared{
        GENERATE(as<std::string_view>{},
                 "const f = fn(xs: [2]i32, s: []i32 = xs[..]): []i32 { return s; };",
                 "const own = fn(): [2]i32 { return .{ 1, 2 }; }; "
                 "const f = fn(xs: [2]i32, s: []i32 = own()[..]): []i32 { _ = xs; return s; };")};
    CAPTURE(declared);
    CHECK(helpers::raised(
        fmt::format("{}\npub const main = fn(): i32 {{ let r = f(.{{ 1, 2 }}); return r[1]; }};\n",
                    declared),
        sema::error::BORROW_OUTLIVED));
    // One that reads an earlier default borrows what that one does
    CHECK(helpers::raised(R"(
        const f = fn<'x, 'a, 'b>(x: &'x i32, a: &'a i32 = x, b: &'b i32 = a): &'b i32 {
            _ = x; _ = a; return b;
        };
        const out = fn(): &i32 { let n: i32 = 7; return f(&n); };
        pub const main = fn(): i32 { return *out(); };
    )",
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(R"(
        const f = fn(xs: []i32, s: []i32 = xs[1..]): []i32 { return s; };
        pub const main = fn(): i32 { const k = [_]i32{ 1, 2 }; return f(k[..])[0]; };
    )") == 2);
}

TEST_CASE("Each interface a method is for gives it defaults of its own") {
    CHECK(helpers::compile_and_run(R"(
        const I = interface { pub const m = fn(&self, x: i32 = 1): i32; };
        const J = interface { pub const m = fn(&self, x: i32 = 2): i32; };
        const S = struct { pub const m = fn(&self, x: i32): i32 { return x; }; };
        impl I for S {}
        impl J for S {}
        pub const main = fn(): i32 { let s: S = .{}; return I.m(&s) * 100 + J.m(&s) * 10 + I.m(&s); };
    )") == 121);
}

TEST_CASE("A default may negate a parameter, never return, or call its own function") {
    const auto [declared, call, gives]{GENERATE(table<std::string_view, std::string_view, u32>({
        {"const f = fn(x: i32, y: i32 = -x): i32 { return x * 2 + y; };", "f(3)", 3},
        {"const f = fn(x: auto, y: i32 = -x): i32 { return x * 2 + y; };", "f(3i32)", 3},
        {"const f = fn(x: i32 = @panic(\"missing\")): i32 { return x; };", "f(5)", 5},
        {"const f = fn(n: i32, m: i32 = f(n - 1, 0)): auto { return n + m; };", "f(4, 3)", 7},
        {"const f = fn(n: i32, comptime L: usize = @src().line): i32 { _ = L; return n; };",
         "f(6)",
         6},
        {"const f = fn(n: i32, comptime L: usize = @src().line): i32 "
         "{ _ = n; return @intCast(L); };",
         "f(6)",
         2},
    }))};
    CAPTURE(declared);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}\npub const main = fn(): i32 {{ return {}; }};\n", declared, call)) == gives);
}

TEST_CASE("A call without its defaults may still be left unused, and says how many it takes") {
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        @[discardable] const f = fn(a: i32, b: i32 = id(a)): i32 {{ return a + b; }};
        pub const main = fn(): i32 {{ f(1); return LOG; }};
    )",
                                               LOGGED)) == 1);
    const auto message{[](std::string_view body) {
        const auto found{helpers::analysis_diagnostics(
            fmt::format("const add = fn(a: i32, b: i32 = 1): i32 {{ return a + b; }};\n"
                        "pub const main = fn(): i32 {{ let k = 1i32; {} }};",
                        body))};
        return found.errors.empty() ? std::string{}
                                    : std::string{UNWRAP(found.errors[0].get_message())};
    }};
    CHECK(message("let f = add; return f(k);").contains("Expected 2 arguments, found 1"));
    CHECK(message("let f = fn(a: i32, b: i32 = 1): i32 |k| { return a + b + k; }; return f();")
              .contains("Expected 1 or 2 arguments, found 0"));
}

TEST_CASE("A default copies nothing move-only, and moves nothing twice, however it ends") {
    constexpr std::string_view OWNER{R"(
const T = struct { n: i32 };
impl builtin.Drop for T { pub const drop = fn(&mut self): void { _ = self; }; }
const use = fn(t: T): void { _ = &t; };
)"};
    const auto [declared, call, code]{
        GENERATE(table<std::string_view, std::string_view, sema::error>({
            {"const f = fn(a: &T, b: T = a): i32 { return a.n + b.n; };",
             "let t: T = .{ .n = 1 }; return f(&t);",
             sema::error::MOVE_ONLY_COPY},
            {"const f = fn(a: &T, b: T = *a): i32 { return a.n + b.n; };",
             "let t: T = .{ .n = 1 }; return f(&t);",
             sema::error::MOVE_ONLY_COPY},
            {"const f = fn(n: i32 = blk: { let x: T = .{ .n = 1 }; let y = move x; use(move x); "
             "_ = &y; @panic(\"stop\"); }): i32 { return n; };",
             "return f();",
             sema::error::READ_OF_UNDEFINED},
            {"const f = fn(n: i32 = blk: { let x: T = .{ .n = 1 }; let y = move x; use(move x); "
             "_ = &y; @panic(\"stop\"); }): i32 { return n; };",
             "return f(1);",
             sema::error::READ_OF_UNDEFINED},
        }))};
    CAPTURE(declared, call);
    CHECK(helpers::raised(
        fmt::format("{}{}\npub const main = fn(): i32 {{ {} }};\n", OWNER, declared, call), code));
}

TEST_CASE("A pattern's own default settles tags in branches of branches") {
    CHECK(helpers::compile_and_run(R"(
        const Maybe = fn(comptime T: type = i32): type {
            return union(enum) { some: T, none: void };
        };
        const take = fn(v: Maybe(auto)): i32 {
            return match (v) { .some(|x|) => x, .none => 0 };
        };
        const go = fn(a: bool, b: bool): i32 {
            return take(if (a) (if (b) .some(5) else .none) else .none);
        };
        pub const main = fn(): i32 { return go(true, true) + go(true, false) + go(false, true); };
    )") == 5);
}

TEST_CASE("A default can't lend what its own block declares") {
    CHECK(helpers::raised("const id = fn(x: i32): i32 { return x; };\n"
                          "const f = fn(n: &i32 = blk: { let x = id(4); break :blk &x; }): i32 "
                          "{ return *n; };\npub const main = fn(): i32 { return f(); };\n",
                          sema::error::BORROW_OUTLIVED));
    // What the whole default makes lasts as long as the call
    CHECK(helpers::compile_and_run("const id = fn(x: i32): i32 { return x; };\n"
                                   "const f = fn(n: &i32 = &id(4)): i32 { return *n; };\n"
                                   "pub const main = fn(): i32 { return f(); };\n") == 4);
}

} // namespace ghoti::tests
