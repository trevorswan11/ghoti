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

constexpr std::string_view MAKERS{R"(
const make = fn(comptime T: type): T { return @intCast(@sizeOf(T)); };
const zeros = fn(comptime T: type, comptime N: usize): [N]T {
    let mut out: [N]T = undefined;
    for (0..N) |i| { out[i] = @intCast(N); }
    return out;
};
const Bad = enum { empty };
const parse = fn(comptime T: type, s: []u8, base: u8 = 10): builtin.Result(T, Bad) {
    if (s.len == 0) { return .err(.empty); }
    return .ok(@intCast(s.len * base));
};
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{MAKERS} + std::string{body});
}

[[nodiscard]] auto raises(std::string_view body, sema::error code) -> bool {
    return helpers::raised(std::string{MAKERS} + std::string{body}, code);
}

} // namespace

TEST_CASE("A call may leave out the `comptime` arguments its result type gives (#1729)") {
    CHECK(run(R"(
        pub const main = fn(): i32 {
            let a: u32 = make();
            let b: [3]u16 = zeros();
            return @intCast(a * 10 + b[2]);
        };
    )") == 43);

    SECTION("as an argument, a return, a field, a branch and in arithmetic") {
        CHECK(run(R"(
            const Pair = struct { a: u16, b: u64 };
            const same = fn(x: u64): u64 { return x; };
            const give = fn(): u32 { return make(); };
            pub const main = fn(): i32 {
                let p: Pair = .{ .a = make(), .b = make() };
                let mut on = true;
                on = p.a == 2;
                let q: u64 = if (on) make() else 1;
                let m: u32 = match (on) { true => make(), false => 7 };
                let n: u32 = 1;
                let total = n + make();
                return @intCast(p.a + p.b + same(make()) + q + give() + m + total);
            };
        )") == 2 + 8 + 8 + 8 + 4 + 4 + 5);
    }

    SECTION("at compile time") {
        CHECK(run(R"(
            const A: u32 = make();
            const B: [2]u8 = zeros();
            pub const main = fn(): i32 {
                let c: u64 = comptime make();
                // A length and a `comptime` argument have to be known, as the call then is
                let xs: [make()]u8 = @splat(1);
                return @intCast(@as(usize, @intCast(A + B[1] + c)) + xs.len + size(make()));
            };
            const size = fn(comptime n: usize): usize { return n; };
        )") == 30);
    }
}

TEST_CASE("A call left without its arguments waits through `?` and `!`") {
    CHECK(run(R"(
        const both = fn(s: []u8): builtin.Result(u32, Bad) {
            let a: u32 = parse(s)?;
            let b: u16 = parse(s, 16)?;
            return .ok(a + b);
        };
        pub const main = fn(): i32 {
            let n: u32 = parse("ab")!;
            return @intCast(both("abc")! + n);
        };
    )") == 30 + 48 + 20);

    SECTION("the whole result, whose own arguments give it") {
        CHECK(run(R"(
            pub const main = fn(): i32 {
                let r: builtin.Result(u8, Bad) = parse("abcd");
                return r!;
            };
        )") == 40);
    }

    SECTION("a type of the program's own that unwraps") {
        CHECK(run(R"(
            const Maybe = fn(comptime T: type): type { return builtin.Option(T); };
            const first = fn(comptime T: type, xs: []T): Maybe(T) {
                if (xs.len == 0) { return .none; }
                return .some(xs[0]);
            };
            const inner = fn(xs: []u8): builtin.Option(u8) {
                let x: u8 = first(xs)?;
                return .some(x + 1);
            };
            pub const main = fn(): i32 { return inner("a")!; };
        )") == 98);
    }
}

TEST_CASE("Each shape a result has gives its parameters") {
    CHECK(run(R"(
        const Box = fn(comptime T: type, comptime n: usize): type { return struct { v: [n]T }; };
        const boxed = fn(comptime T: type, comptime n: usize): Box(T, n) { return .{ .v = zeros() }; };
        const pointer = fn(comptime T: type, p: ^T): ^T { return p; };
        const pair = fn(comptime A: type, comptime B: type): struct { A, B } { return .{ make(), make() }; };
        pub const main = fn(): i32 {
            let b: Box(u8, 5) = boxed();
            let x: u32 = 6;
            let p: ^u32 = pointer(^x);
            let t: struct { u8, u32 } = pair();
            return @intCast(b.v[4] + *p + t[0] + t[1]);
        };
    )") == 16);

    SECTION("a view that may be written fits one that only reads") {
        CHECK(run(R"(
            const all = fn(comptime T: type, xs: []mut T): []mut T { return xs; };
            pub const main = fn(): i32 {
                let mut xs: [2]u8 = .{ 4, 5 };
                let ys: []u8 = all(xs[0..]);
                return ys[1];
            };
        )") == 5);
    }
}

TEST_CASE("A method leaves out the arguments after its receiver") {
    CHECK(run(R"(
        const Pool = struct {
            next: i32,
            pub const take = fn(&self, comptime T: type): T { return @intCast(self.next); };
            pub const add = fn(&self, comptime T: type, more: i32): builtin.Option(T) {
                return .some(@intCast(self.next + more));
            };
        };
        pub const main = fn(): i32 {
            let p: Pool = .{ .next = 7 };
            let a: u8 = p.take();
            let b: u16 = p.add(3)!;
            let c: u32 = Pool.take(&p);
            return @intCast(a + b + c);
        };
    )") == 24);
}

TEST_CASE("What a call that writes its arguments means stays the same") {
    CHECK(run(R"(
        // A default is used as it is today, whatever the result is used as
        const sized = fn(comptime T: type = u8): usize { return @sizeOf(T); };
        const count = fn(comptime T: type, xs: T...): usize { return xs.len; };
        const nth = fn(comptime n: usize, x: usize = 1): [n]u8 { return @splat(@intCast(x)); };
        pub const main = fn(): i32 {
            let a: u32 = parse(u32, "ab")!;
            let b: [3]u8 = nth(3);
            return @intCast(sized() + count(u8, 1, 2) + a + b[0]);
        };
    )") == 1 + 2 + 20 + 1);
}

TEST_CASE("A result's `where` bounds are checked once its parameters are known") {
    constexpr std::string_view bounded{R"(
        const Small = interface { pub const small = fn(): @This(); };
        impl Small for u8 { pub const small = fn(): u8 { return 9; }; }
        const least = fn(comptime T: type): T where T: Small { return T.small(); };
        const again = fn(comptime T: type): T where T: Small { return least(); };
    )"};
    CHECK(run(std::string{bounded} + "pub const main = fn(): i32 { let a: u8 = least(); let b: u8 "
                                     "= again(); return a + b; };") == 18);
    CHECK(raises(std::string{bounded} +
                     "pub const main = fn(): i32 { let a: u32 = least(); return 0; };",
                 sema::error::UNMET_BOUND));
}

TEST_CASE("A value moved out of a call that left arguments out is dropped once") {
    CHECK(run(R"(
        let mut dropped: i32 = 0;
        @[move_only] const Own = struct { v: i32 };
        impl builtin.Drop for Own { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const wrap = fn(comptime T: type, v: T): builtin.Option(T) { return .some(move v); };
        pub const main = fn(): i32 {
            {
                let a: Own = wrap(Own{ .v = 3 })!;
                let b: Own = .{ .v = 4 };
                let c: builtin.Option(Own) = wrap(move b);
                _ = a.v;
                _ = &c;
            }
            return dropped;
        };
    )") == 7);
}

TEST_CASE("The result borrows from the argument its parameter takes, whatever is left out") {
    CHECK(raises(R"(
        const view = fn(comptime T: type, xs: []T): []T { return xs; };
        pub const main = fn(): i32 {
            let mut out: []u8 = "";
            {
                let xs: [2]u8 = .{ 1, 2 };
                out = view(xs[0..]);
            }
            return out[0];
        };
    )",
                 sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A method whose impl its result picks waits through `?` as well") {
    CHECK(run(R"(
        const TryInto = fn(comptime T: type): type {
            return interface { pub const try_into = fn(self): builtin.Result(T, Bad); };
        };
        impl TryInto(u8) for u32 {
            pub const try_into = fn(self): builtin.Result(u8, Bad) { return .ok(@truncate(self)); };
        }
        impl TryInto(bool) for u32 {
            pub const try_into = fn(self): builtin.Result(bool, Bad) { return .ok(self != 0); };
        }
        pub const main = fn(): i32 {
            let x: u32 = 5;
            let a: u8 = x.try_into()!;
            let b: bool = x.try_into()!;
            return @as(i32, a) * 10 + @intFromBool(b);
        };
    )") == 51);
}

TEST_CASE("A call says what it needs where its result type gives nothing") {
    CHECK(raises("pub const main = fn(): i32 { let a = make(); return 0; };",
                 sema::error::TYPE_MISMATCH));
    CHECK(raises(
        "pub const main = fn(): i32 { let a: [2]u8 = make(); let b: u8 = zeros(); return 0; };",
        sema::error::TYPE_MISMATCH));
    // Nothing in `usize` gives `T`, so it's a call with too few arguments
    CHECK(raises("const size = fn(comptime T: type): usize { return @sizeOf(T); };"
                 "pub const main = fn(): i32 { let a: usize = size(); return 0; };",
                 sema::error::ARITY_MISMATCH));
}

TEST_CASE("A condition gives a call that left its type out a `bool`") {
    CHECK(run(R"(
        const flag = fn(comptime T: type, x: i32): T { return x > 1; };
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            if (flag(2)) { n += 1; }
            if (!flag(1)) { n += 2; }
            if (flag(2) and flag(3)) { n += 4; }
            while (flag(n)) { n -= 5; }
            if comptime (flag(5)) { n += 40; }
            return n;
        };
    )") == 37);
    CHECK(raises("pub const main = fn(): i32 { let a = make() + make(); return 0; };",
                 sema::error::TYPE_MISMATCH));
    CHECK(raises("pub const main = fn(): i32 { let a = make().x; return 0; };",
                 sema::error::TYPE_MISMATCH));
}

TEST_CASE(
    "A call that left arguments out is made once, as `@call` asked and where it was written") {
    CHECK(run(R"(
        let mut calls: i32 = 0;
        const count = fn(comptime T: type): T { calls += 1; return @intCast(calls); };
        const nested = fn(comptime T: type): builtin.Result(builtin.Option(T), Bad) {
            return .ok(.some(count()));
        };
        pub const main = fn(): i32 {
            let on = calls == 0;
            let a: u32 = if (on) count() else 7;
            let b: u32 = @call(.never_inline, count);
            let c: u8 = nested()!!;
            let d: u16 = @call(.compile_time, make);
            return @intCast(a + b + c + d + @as(u32, @intCast(calls)) * 10);
        };
    )") == 1 + 2 + 3 + 2 + 30);
}

TEST_CASE("A call that waits for its type runs where it is written") {
    constexpr std::string_view counted{R"(
        let mut calls: u32 = 0;
        const next = fn(comptime T: type): T { calls += 1; return @intCast(calls); };
        const tried = fn(comptime T: type): builtin.Result(T, Bad) { calls += 1; return .ok(@intCast(calls)); };
        const bump = fn(): u32 { calls += 1; return calls; };
        const pair = fn(a: u32, b: u32): u32 { return a * 10 + b; };
        const Count = struct { v: u32, pub const make = fn(): Count { calls += 1; return .{ .v = calls }; }; };
        const counts = fn(a: Count, b: u32): u32 { return a.v * 10 + b; };
        const Into = fn(comptime T: type): type { return interface { pub const into = fn(self): T; }; };
        impl Into(u32) for bool { pub const into = fn(self): u32 { calls += 1; return calls; }; }
        impl Into(u8) for bool { pub const into = fn(self): u8 { return 0; }; }
    )"};
    const auto                 with{
        [&](std::string_view main) { return std::string{counted} + std::string{main}; }};
    const std::string_view call{GENERATE("pair(next(), bump())",
                                         "pair(next(u32), bump())",
                                         "pair(tried()!, bump())",
                                         "counts(.make(), bump())",
                                         "pair(true.into(), bump())",
                                         "pair(next(), calls + 1)")};
    CAPTURE(call);
    CHECK(run(with(fmt::format("pub const main = fn(): i32 {{ return @intCast({}); }};", call))) ==
          12);
    // In a literal, and with a call after it that leaves out its own
    CHECK(run(with(R"(
        const Two = struct { a: u32, b: u32 };
        pub const main = fn(): i32 {
            let t: Two = .{ .a = next(), .b = next() };
            let u: [2]u32 = .{ next(), bump() };
            return @intCast(t.a * 100 + t.b * 10 + u[0] + u[1] - 5);
        };
    )")) == 122);
}

TEST_CASE("What a call that left arguments out borrows is still dropped once") {
    CHECK(run(R"(
        let mut dropped: i32 = 0;
        const Own = struct { v: i32 };
        impl builtin.Drop for Own { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const own = fn(): Own { return .{ .v = 3 }; };
        const read = fn(comptime T: type, x: &Own): T { return @intCast(x.v); };
        pub const main = fn(): i32 {
            let n: i32 = read(own());
            let m = read(i32, own());
            return dropped * 10 + n + m;
        };
    )") == 66);
}

TEST_CASE("What a call releases goes by the parameter it is given for") {
    constexpr std::string_view tasks{R"(
        @[must_release] const Task = struct { v: i32, pub const wait = fn(self): void { _ = self; }; };
        const f = fn(comptime T: type, @[releases] a: &mut Task, b: &mut Task): T {
            _ = b;
            a.v = 0;
            return 1;
        };
    )"};
    CHECK(raises(std::string{tasks} + R"(
        pub const main = fn(): i32 {
            let mut a: Task = .{ .v = 1 };
            let mut b: Task = .{ .v = 1 };
            let n: i32 = f(&mut a, &mut b);
            return n;
        };
    )",
                 sema::error::UNRELEASED_VALUE));
}

TEST_CASE("A result that isn't quite what is wanted is still refused") {
    CHECK(raises("const two = fn(comptime T: type): [2]T { return @splat(1); };"
                 "pub const main = fn(): i32 { let a: [3]u8 = two(); return a[0]; };",
                 sema::error::TYPE_MISMATCH));
    constexpr std::string_view small{
        "const fill = fn(comptime N: u8): [N]u8 { return @splat(N); };"};
    CHECK(run(std::string{small} +
              "pub const main = fn(): i32 { let a: [255]u8 = fill(); return a[0]; };") == 255);
    CHECK(raises(std::string{small} +
                     "pub const main = fn(): i32 { let a: [300]u8 = fill(); return a[0]; };",
                 sema::error::LITERAL_OUT_OF_RANGE));
    // A known condition still leaves its other arm alone
    CHECK(run("const flag = fn(comptime T: type): T { return true; };"
              "pub const main = fn(): i32 { let n: i32 = if (comptime flag()) 1 else (1 / 0); "
              "return n; "
              "};") == 1);
}

TEST_CASE(
    "Compile time runs a call that left arguments out where it is written, as run time does") {
    constexpr std::string_view counts{R"(
        const C = struct { n: i32 };
        const next = fn(comptime T: type, c: &mut C): T { c.n = c.n * 10 + 1; return @intCast(c.n); };
        const tried = fn(comptime T: type, c: &mut C): builtin.Option(T) {
            c.n = c.n * 10 + 1;
            return .some(@intCast(c.n));
        };
        const bump = fn(c: &mut C): i32 { c.n = c.n * 10 + 2; return c.n; };
        const pair = fn(a: i32, b: i32): i32 { return a * 1000 + b; };
        const nest = fn(c: &mut C, depth: i32): i32 {
            if (depth == 0) return bump(c);
            return pair(next(c), nest(c, depth - 1)) % 100000;
        };
    )"};
    const std::string_view     body{
        GENERATE("return pair(next(&mut c), bump(&mut c));",
                 "return pair(tried(&mut c)!, bump(&mut c));",
                 "return pair(bump(&mut c), next(&mut c));",
                 "let a: i32 = next(&mut c) + bump(&mut c); return a;",
                 "return pair(pair(next(&mut c), bump(&mut c)), c.n);",
                 "return pair(if (c.n == 0) next(&mut c) else 1, bump(&mut c));",
                 "return pair(next(&mut c), pair(next(&mut c), bump(&mut c)));",
                 "return nest(&mut c, 3);")};
    CAPTURE(body);
    CHECK(run(std::string{counts} +
              fmt::format("const go = fn(): i32 {{ let mut c: C = .{{ .n = 0 }}; {} }};"
                          "const KNOWN = go();"
                          "pub const main = fn(): i32 {{ return if (go() == KNOWN) 1 else 2; }};",
                          body)) == 1);
    CHECK(run(std::string{counts} + R"(
        const go = fn(): i32 { let mut c: C = .{ .n = 0 }; return pair(next(&mut c), bump(&mut c)); };
        const KNOWN = go();
        pub const main = fn(): i32 { return if (KNOWN == 1012) 1 else 2; };
    )") == 1);
}

TEST_CASE("What a call releases is known at compile time too, and the rest is named") {
    const std::string_view call{GENERATE("let n: i32 = f(&mut first, &mut second); return n;",
                                         "let r: R = .of(&mut first, &mut second); return r.n;")};
    CAPTURE(call);
    const auto found{helpers::type_check_diags(fmt::format(R"(
        @[must_release] const Task = struct {{ v: i32, pub const wait = fn(self): void {{ _ = self; }}; }};
        const f = fn(comptime T: type, @[releases] a: &mut Task, b: &mut Task): T {{
            _ = b;
            a.v = 0;
            return 1;
        }};
        const R = struct {{
            n: i32,
            pub const of = fn(@[releases] a: &mut Task, b: &mut Task): R {{ _ = b; a.v = 0; return .{{ .n = 1 }}; }};
        }};
        const go = fn(): i32 {{
            let mut first: Task = .{{ .v = 1 }};
            let mut second: Task = .{{ .v = 1 }};
            {}
        }};
        const KNOWN = go();
        pub const main = fn(): i32 {{ return KNOWN; }};
    )",
                                                           call))};
    CHECK(found.has_code(sema::error::UNRELEASED_VALUE));
    CHECK(found.message_contains("'second' is"));
    CHECK_FALSE(found.message_contains("'first' is"));
}

TEST_CASE("A call that waits for its type is never left out of the program in silence") {
    const std::string_view use{GENERATE("next();",
                                        "next()?;",
                                        "if (calls == 0) next();",
                                        "defer next();",
                                        "match (calls) { 0 => next(), _ => {} }",
                                        "_ = next();",
                                        "n.into();",
                                        "_ = n.into();",
                                        "match (next()) { 1 => {}, _ => {} }",
                                        "if (next()) |v| { _ = v; }",
                                        "while (next()) |v| { _ = v; }",
                                        "_ = .{ 1, next() };",
                                        "_ = .{ .a = .{ n.into() } };",
                                        "_ = if comptime (1 == 1) n.into() else n.into();")};
    CAPTURE(use);
    CHECK(helpers::raised(fmt::format(R"(
        let mut calls: i32 = 0;
        let mut n: i32 = 0;
        const M = struct {{ v: i32 }};
        impl builtin.From(i32) for M {{ pub const from = fn(x: i32): M {{ return .{{ .v = x }}; }}; }}
        const next = fn(comptime T: type): builtin.Result(T, i32) {{ calls += 1; return .err(1); }};
        const go = fn(): builtin.Result(void, i32) {{ {} return .ok; }};
        pub const main = fn(): i32 {{ _ = go(); return calls; }};
    )",
                                      use),
                          sema::error::TYPE_MISMATCH));
    // An index says what it is
    CHECK(helpers::compile_and_run(
              "const mk = fn(comptime T: type, a: i32): T { return @intCast(a); };"
              "pub const main = fn(): i32 { let xs = [_]i32{ 4, 5, 6 }; return xs[mk(2)]; };") ==
          6);
}

} // namespace ghoti::tests
