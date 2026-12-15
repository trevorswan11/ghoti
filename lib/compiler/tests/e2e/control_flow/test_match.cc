#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/arena.hh>

#include "compiler/ast/ast.hh"
#include "compiler/sema/error.hh"
#include "compiler/syntax/parser.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Match over a tagged union dispatches to the active field") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) { a: i32, b: i32 };
        pub const main = fn(): i32 {
            let mut u = U{ .b = 7 };
            return match (u) {
                .a => 1,
                .b => 2,
            };
        };
    )") == 2);
}

TEST_CASE("A catch-all arm is tried last wherever it's written") {
    SECTION("before a value arm at runtime") {
        CHECK(helpers::compile_and_run(R"(
            const pick = fn(x: i32): i32 {
                return match (x) { _ => 1, 5 => 2 };
            };
            pub const main = fn(): i32 {
                let mut x: i32 = 0;
                x = 5;
                let hit = pick(x);
                x = 6;
                return hit * 10 + pick(x);
            };
        )") == 21);
    }

    SECTION("between arms as a statement") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut x: i32 = 0;
                x = 7;
                let mut r: i32 = 0;
                match (x) {
                    1 => { r = 1; },
                    _ => { r = 2; },
                    7 => { r = 3; },
                };
                return r;
            };
        )") == 3);
    }

    SECTION("before a union variant") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .a = 4 };
                u = U{ .b = 9 };
                return match (u) {
                    _ => 1,
                    .b(|v|) => v,
                };
            };
        )") == 9);
    }

    SECTION("before an enum variant") {
        CHECK(helpers::compile_and_run(R"(
            const E = enum { a, b, c };
            pub const main = fn(): i32 {
                let mut e = E.a;
                e = E.c;
                return match (e) {
                    _ => 1,
                    .c => 2,
                };
            };
        )") == 2);
    }

    SECTION("agrees with the same match folded at compile time") {
        CHECK(helpers::compile_and_run(R"(
            const pick = fn(x: i32): i32 {
                return match (x) { _ => 1, 5 => 2 };
            };
            const FOLDED: i32 = pick(5);
            pub const main = fn(): i32 {
                let mut x: i32 = 0;
                x = 5;
                return if (pick(x) == FOLDED) 1 else 0;
            };
        )") == 1);
    }
}

TEST_CASE("A plain match arm capture reads the current field value") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) { a: i32 };
        pub const main = fn(): i32 {
            let u = U{ .a = 5 };
            return match (u) {
                .a(|v|) => v + 10,
            };
        };
    )") == 15);
}

TEST_CASE("A plain match arm capture binds a pointer-typed payload by value") {
    SECTION("pointer payload, union built inline") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: ^mut u8, err: u32 };
            pub const main = fn(): i32 {
                let mut x: u8 = 9u8;
                let p: ^mut u8 = ^mut x;
                let r: U = .{ .ok = p };
                let q = match (r) { .ok(|v|) => v, .err => nullptr };
                return if (q == p) 1 else 0;
            };
        )") == 1);
    }

    SECTION("pointer payload, returned from a function") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: ^mut u8, err: u32 };
            const mk = fn(p: ^mut u8): U { return .{ .ok = p }; };
            pub const main = fn(): i32 {
                let mut x: u8 = 9u8;
                let p: ^mut u8 = ^mut x;
                let q = match (mk(p)) { .ok(|v|) => v, .err => nullptr };
                return if (q == p) 1 else 0;
            };
        )") == 1);
    }

    SECTION("opaque-pointer payload written through after capture") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: ^mut opaque, err: u32 };
            const mk = fn(p: ^mut opaque): U { return .{ .ok = p }; };
            pub const main = fn(): i32 {
                let mut cell: i32 = 0;
                let p: ^mut opaque = @ptrCast(^mut opaque, ^mut cell);
                let q = match (mk(p)) { .ok(|h|) => h, .err => nullptr };
                let back: ^mut i32 = @ptrCast(^mut i32, q);
                *back = 42;
                return cell;
            };
        )") == 42);
    }
}

TEST_CASE("Match arm capture mutates the matched union field in place") {
    SECTION("By mutable reference") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|&mut v|) => { v = v + 10; },
                    _ => {},
                };
                return u.a;
            };
        )") == 15);
    }

    SECTION("By mutable pointer") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|^mut v|) => { *v = *v + 10; },
                    _ => {},
                };
                return u.a;
            };
        )") == 15);
    }
}

TEST_CASE("Match arm capture mutates a struct field matcher (dot_expr) in place") {
    CHECK(helpers::compile_and_run(R"(
        const Box = struct { val: i32 };
        pub const main = fn(): i32 {
            let mut b = Box{ .val = 5 };
            match (b.val) {
                5 |&mut v| => { v = v + 10; },
                _ => {},
            };
            return b.val;
        };
    )") == 15);
}

TEST_CASE("Match arm capture mutates an array element matcher (index_expr) in place") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut arr = [3]mut i32{1, 2, 3};
            match (arr[1]) {
                2 |&mut v| => { v = v + 10; },
                _ => {},
            };
            return arr[1];
        };
    )") == 12);
}

TEST_CASE("A non-value capture over an rvalue match matcher is rejected") {
    helpers::expect_compile_error(R"(
        const get_five = fn(): i32 {
            return 5;
        };

        pub const main = fn(): i32 {
            match (get_five()) {
                5 |&mut v| => { v = v + 10; },
                _ => {},
            };
            return 0;
        };
    )");
}

TEST_CASE("A non-value capture over an rvalue for-loop iterable is rejected") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            for (0..10) |&mut v| {
                v = v + 1;
            };
            return 0;
        };
    )");
}

TEST_CASE("Match arm capture mutates a whole-value (non-union) scrutinee by mutable reference") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 5;
            match (x) {
                5 |&mut v| => { v = v + 10; },
                _ => {},
            };
            return x;
        };
    )") == 15);
}

TEST_CASE("A range match arm dispatches on interval membership") {
    constexpr std::string_view program{R"(
        const classify = fn(n: i32): i32 {
            return match (n) {
                0..10 => 1,
                10..=20 |v| => v,
                _ => -1,
            };
        };
        pub const main = fn(): i32 {
            return classify(3) + classify(20) + classify(99);
        };
    )"};
    // 1 (0..10) + 20 (10..=20 capture) + -1 (catch-all) == 20
    CHECK(helpers::compile_and_run(program) == 20);
}

TEST_CASE("'match comptime' selects its arm at compile time") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            return match comptime (2) {
                1 => 10,
                2 => 20,
                _ => missing(),
            };
        };
    )") == 20);
}

TEST_CASE("'match comptime' arm binds a capture to the folded scrutinee") {
    CHECK(helpers::compile_and_run(R"(
        const LEVEL = 2;
        pub const main = fn(): i32 {
            return match comptime (LEVEL) {
                0 |v| => v,
                1 |v|, 2 |v|, 3 |v| => v * 10,
                _ => -1,
            };
        };
    )") == 20);
}

TEST_CASE("'match comptime' capture works per generic instantiation") {
    constexpr std::string_view program{R"(
        const scaled = fn(comptime n: i32): i32 {
            return match comptime (n) {
                1 |v|, 2 |v| => v * 10,
                _ => 0,
            };
        };
        pub const main = fn(): i32 {
            return scaled(2) + scaled(9);
        };
    )"};
    CHECK(helpers::compile_and_run(program) == 20);
}

TEST_CASE("'match comptime' folds per generic instantiation") {
    constexpr std::string_view program{R"(
        const tag = fn(comptime T: type): i32 {
            return match comptime (T) {
                i32 => 4,
                i64 => 8,
                _ => 0,
            };
        };
        pub const main = fn(): i32 {
            return tag(i32) + tag(i64);
        };
    )"};
    CHECK(helpers::compile_and_run(program) == 12);
}

TEST_CASE("A multi-value match arm is taken when any listed pattern matches") {
    constexpr std::string_view program{R"(
        const kind = fn(n: i32): i32 {
            return match (n) {
                0 |v|, 2 |v|, 4..8 |v| => v + 1,
                1, 3 => 100,
                _ => -1,
            };
        };
        pub const main = fn(): i32 {
            return kind(2) + kind(3) + kind(6) + kind(9);
        };
    )"};
    // 3 (0,2,4..8 -> v+1) + 100 (1,3) + 7 (4..8 -> v+1) + -1 (catch-all) == 109
    CHECK(helpers::compile_and_run(program) == 109);
}

TEST_CASE("A multi-value match arm accepts a trailing comma after the last pattern") {
    CHECK(helpers::compile_and_run(R"(
        const kind = fn(n: i32): i32 {
            return match (n) {
                0, 2, 4, => 10,
                1, 3, => 20,
                _ => 0,
            };
        };
        pub const main = fn(): i32 { return kind(2) + kind(3) + kind(9); };
    )") == 30);
}

TEST_CASE("A range match arm accepts runtime endpoints") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 7;
            let mut lo: i32 = 5;
            let mut hi: i32 = 9;
            return match (x) {
                lo..hi => 1,
                _ => 0,
            };
        };
    )") == 1);
}

TEST_CASE("A match arm with a diverging block body does not poison the result type") {
    SECTION("Capturing arm returns, other arm yields a value") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: i32 };
            const pick = fn(u: U): i32 {
                let v = match (u) {
                    .ok(|h|)  => h + 1,
                    .err(|e|) => { return e * 100; },
                };
                return v;
            };
            pub const main = fn(): i32 {
                return pick(U{ .ok = 7 }) + pick(U{ .err = 2 });
            };
        )") == 208);
    }

    SECTION("Catch-all arm returns on a runtime scrutinee") {
        CHECK(helpers::compile_and_run(R"(
            const pick = fn(n: i32): i32 {
                let v = match (n) {
                    1 => 10,
                    _ => { return 99; },
                };
                return v + 1;
            };
            pub const main = fn(): i32 { return pick(5); };
        )") == 99);
    }
}

TEST_CASE("An anonymous `|_|` match arm capture consumes the payload and binds nothing") {
    SECTION("Over an i32 union arm, in value position") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: i32 };
            const f = fn(x: i32): U {
                return if (x < 0) U{ .err = x }; else U{ .ok = x };
            };
            pub const main = fn(): i32 {
                return match (f(3)) { .ok => 0, .err(|e|) => e };
            };
        )") == 0);
    }

    SECTION("Over a void union arm") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: void, err: i32 };
            pub const main = fn(): i32 {
                return match (U{ .ok = {} }) { .ok => 7, .err(|e|) => e };
            };
        )") == 7);
    }

    SECTION("In statement position") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: i32 };
            pub const main = fn(): i32 {
                let mut out: i32 = 0;
                match (U{ .ok = 9 }) {
                    .ok => { out = 5; },
                    .err => { out = 1; },
                };
                return out;
            };
        )") == 5);
    }
}

TEST_CASE("A direct `union == .field` comparison checks the active field") {
    SECTION("True when the field is active") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .b = 3 };
                if (u == .b) { return 42; }
                return 0;
            };
        )") == 42);
    }

    SECTION("False when a different field is active") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .b = 3 };
                if (u == .a) { return 42; }
                return 0;
            };
        )") == 0);
    }

    SECTION("!= negates the comparison") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: i32 };
            pub const main = fn(): i32 {
                let mut u = U{ .b = 3 };
                if (u != .a) { return 42; }
                return 0;
            };
        )") == 42);
    }

    SECTION("Compares through a `&` reference") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: void };
            const is_b = fn(u: &U): bool { return u == .b; };
            const not_a = fn(u: &mut U): bool { return u != .a; };
            pub const main = fn(): i32 {
                let mut u = U{ .b = {} };
                if (is_b(&u) and not_a(&mut u)) { return 42; }
                return 0;
            };
        )") == 42);
    }

    SECTION("Compares a `&self` receiver inside a type constructor") {
        CHECK(helpers::compile_and_run(R"(
            const Opt = fn(comptime T: type): type {
                return union(enum) {
                    some: T,
                    none: void,
                    pub const get_or = fn(&self, default: T): T {
                        if (self == .none) { return default; }
                        return match (self) {
                            .some(|s|) => s,
                            .none => default,
                        };
                    };
                };
            };
            pub const main = fn(): i32 {
                let a: Opt(i32) = .{ .some = 40 };
                let b: Opt(i32) = .{ .none = {} };
                return a.get_or(0) + b.get_or(2);
            };
        )") == 42);
    }
}

TEST_CASE("an `undefined` value arm/branch takes the surrounding result type, not a poison type") {
    SECTION("match arm") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: i32 };
            pub const main = fn(): i32 {
                let u = U{ .ok = 40 };
                let v = match (u) { .ok(|x|) => x, .err => undefined };
                return v + 2;
            };
        )") == 42);
    }
    SECTION("if branch") {
        CHECK(helpers::compile_and_run(R"(
            const pick = fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 {
                let v = if (true) pick(42) else undefined;
                return v;
            };
        )") == 42);
    }
}

TEST_CASE("a lone call in an `if`/`match` value arm is not a discarded result") {
    const auto ok{[](std::string_view body) { helpers::expect_accepted(body); }};

    SECTION("match arm, with capture") {
        ok(R"(
            const U = union(enum) { ok: i32, err: i32 };
            const positive = fn(n: i32): bool { return n > 0; };
            pub const main = fn(): i32 {
                let u = U{ .ok = 5 };
                let b = match (u) { .ok(|n|) => positive(n), .err => false };
                return if (b) 1 else 0;
            };
        )");
    }
    SECTION("if branch") {
        ok(R"(
            const positive = fn(n: i32): bool { return n > 0; };
            pub const main = fn(): i32 {
                let b = if (true) positive(5) else false;
                return if (b) 1 else 0;
            };
        )");
    }
}

TEST_CASE("a by-reference param read across sibling match arms and later blocks") {
    CHECK(helpers::compile_and_run(R"(
        const Whence = enum { start = 0, current = 1, end = 2 };
        const S = struct { pub buf: []mut u8, pub pos: usize };
        const seek = fn(s: &mut S, offset: i64, whence: Whence): i64 {
            let base: i64 = match (whence) {
                .start => 0,
                .current => @intCast(i64, s.pos),
                .end => @intCast(i64, s.buf.len),
            };
            let target = base + offset;
            if (target < 0 or target > @intCast(i64, s.buf.len)) { return -1; }
            s.pos = @intCast(usize, target);
            return target;
        };
        pub const main = fn(): i32 {
            let mut backing = [8uz]mut u8{ 0, 0, 0, 0, 0, 0, 0, 0 };
            let mut s = S{ .buf = backing[0..8], .pos = 2uz };
            return @intCast(i32, seek(&mut s, 3i64, Whence.current));
        };
    )") == 5);
}

TEST_CASE("`match` capture of pointer union payload binds slot correctly") {
    const auto exit_code{helpers::compile_and_run(R"(
        const PtrUnion = union(enum) { ptr: ^i32, val: i32 };
        pub const main = fn(): i32 {
            let mut x: i32 = 7;
            let u: PtrUnion = .{ .ptr = ^x };
            return match (u) {
                .ptr(|p|) => *p,
                .val(|v|) => v,
            };
        };
    )")};
    CHECK(exit_code == 7);
}

TEST_CASE("Match directly on reference types without dereferencing") {
    SECTION("Match on &union with value capture") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: bool };
            const check = fn(u: &U): i32 {
                return match (u) {
                    .ok(|v|) => v * 2,
                    .err => -1,
                };
            };
            pub const main = fn(): i32 {
                let u = U{ .ok = 21 };
                return check(&u);
            };
        )") == 42);
    }

    SECTION("Match on &mut union with mutation") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { ok: i32, err: bool };
            const mutate = fn(u: &mut U): void {
                match (u) {
                    .ok(|&mut v|) => { v += 10; },
                    .err => {},
                };
            };
            pub const main = fn(): i32 {
                let mut u = U{ .ok = 32 };
                mutate(&mut u);
                return match (u) {
                    .ok(|v|) => v,
                    .err => 0,
                };
            };
        )") == 42);
    }

    SECTION("Match on &self method in struct/union") {
        CHECK(helpers::compile_and_run(R"(
            const Opt = union(enum) { some: i32, none: void };
            impl Opt {
                pub const is_some = fn(&self): bool {
                    return match (self) {
                        .some => true,
                        .none => false,
                    };
                };
            }
            pub const main = fn(): i32 {
                let o = Opt{ .some = 100 };
                return if (o.is_some()) 42 else 0;
            };
        )") == 42);
    }

    SECTION("Match on &enum") {
        CHECK(helpers::compile_and_run(R"(
            const Color = enum { red, green, blue };
            const code = fn(c: &Color): i32 {
                return match (c) {
                    .red => 1,
                    .green => 2,
                    .blue => 3,
                };
            };
            pub const main = fn(): i32 {
                let c = Color.green;
                return code(&c);
            };
        )") == 2);
    }

    SECTION("Match on &primitive integer") {
        CHECK(helpers::compile_and_run(R"(
            const classify = fn(n: &i32): i32 {
                return match (n) {
                    0 => 10,
                    1 => 20,
                    _ => 30,
                };
            };
            pub const main = fn(): i32 {
                let x: i32 = 1;
                return classify(&x);
            };
        )") == 20);
    }
}

TEST_CASE("A match with a void block arm and a bare `@panic` arm resolves to void") {
    CHECK(helpers::compile_and_run(R"(
        const R = union(enum) { ok: void, err: i32 };
        pub const main = fn(): i32 {
            let r: R = .{ .ok = {} };
            match (r) {
                .ok => {},
                .err => @panic("boom"),
            };
            return 0;
        };
    )") == 0);
}

TEST_CASE("A match with a value arm and a bare `@panic` arm resolves to the value's type") {
    CHECK(helpers::compile_and_run(R"(
        const R = union(enum) { ok: i32, err: i32 };
        pub const main = fn(): i32 {
            let r: R = .{ .ok = 7 };
            return match (r) {
                .ok(|v|) => v,
                .err => @panic("boom"),
            };
        };
    )") == 7);
}

TEST_CASE("a `match` statement with a block arm next to a value arm has no value") {
    CHECK(helpers::compile_and_run_tests(R"(
        const noop = fn(): void {};
        test "statement" {
            let x: i32 = 1;
            match (x) {
                1 => {
                    defer noop();
                    @expect(true);
                },
                _ => @expect(false, "unreachable"),
            }
        }
    )") == 0);
}

TEST_CASE("A match arm may yield an `extern struct` type") {
    CHECK(helpers::compile_and_run(R"(
        const Abi = match comptime (@targetEndian()) {
            .little => extern struct { lo: u64, hi: u64 },
            .big => extern struct { hi: u64, lo: u64 },
        };
        pub const main = fn(): i32 {
            const a: Abi = .{ .lo = 2, .hi = 40 };
            return @intCast(a.lo + a.hi + @as(u64, @sizeOf(Abi)) - 16);
        };
    )") == 42);
}

TEST_CASE("A float match compares each arm's rounded literal, and ranges, at runtime") {
    CHECK(helpers::compile_and_run(R"(
        const classify = fn(x: f32): i32 {
            return match (x) {
                0.0 => 1,
                0.1 => 2,
                0.25..1.0 => 3,
                1.0..=2.0 => 4,
                _ => 5,
            };
        };
        pub const main = fn(): i32 {
            let mut neg_zero: f32 = -0.0;
            let mut tenth: f32 = 0.1;
            let mut half: f32 = 0.5;
            let mut two: f32 = 2.0;
            let mut big: f32 = 9.0;
            let mut zero: f32 = 0.0;
            let nan = zero / zero;
            let total = classify(neg_zero) + classify(tenth) * 10 + classify(half) * 100 +
                        classify(two) * 1000 + classify(big) * 10000;
            return if (total == 1 + 20 + 300 + 4000 + 50000 and classify(nan) == 5) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("A float match needs a `_` arm and rejects arms that round to the same value") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let mut x: f64 = 1.0;
            return match (x) { 1.0 => 1, 2.0 => 2 };
        };
    )");

    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let mut x: f32 = 1.0;
            return match (x) { 0.1 => 1, 0.10000000149 => 2, _ => 3 };
        };
    )");
}

TEST_CASE("A compile-time match reads through references and captures known values by reference") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32, b: i32 };
        const R = struct { r: &i32 };
        const g: i32 = 5;
        const t = fn(): i32 {
            let mut s: S = .{ .a = 1, .b = 2 };
            let by_ref = &s;
            let read = match (by_ref) { .{ .a = 1, .b = |b| } => b, _ => 0 };
            let a: [2]i32 = .{ 7, 2 };
            let first = match (a) { .{ |&x|, _ } => x };
            let r: R = .{ .r = &g };
            let field = match (r) { .{ .r = 5 } => 100, _ => 0 };
            return read + first * 10 + field;
        };
        const v = t();
        pub const main = fn(): i32 { return v; };
    )") == 172);
}

TEST_CASE("A variant pattern needs a tagged union and a guard can't leave the match") {
    CHECK(helpers::raised(R"(
        const S = struct { a: i32 };
        const f = fn(): i32 { let s: S = .{ .a = 1 }; return match (s) { .a(x) => x, _ => 0 }; };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
    CHECK(helpers::raised(R"(
        const t = fn(): i32 {
            const x: i32 = 4;
            return match (x) { |v| if (blk: { return 7; }) => v, _ => 0 };
        };
        const res = t();
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
}

TEST_CASE("An unroll arm makes one arm per value the others leave") {
    constexpr std::string_view weights{R"(
        const Color = enum { red, green, blue };
        const weight = fn(comptime c: Color): i32 {
            return match comptime (c) { .red => 1, .green => 2, .blue => 3 };
        };
    )"};

    SECTION("an enum's values, each known at compile time") {
        CHECK(helpers::compile_and_run(std::string{weights} + R"(
            const f = fn(c: Color): i32 {
                return match (c) {
                    .red => 4,
                    unroll |x| => weight(x),
                };
            };
            pub const main = fn(): i32 { return f(.red) * 16 + f(.green) * 4 + f(.blue); };
        )") == 75);
    }

    SECTION("a tagged union's payloads, each with its own type") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { small: u8, wide: u64, none: void };
            const size = fn(u: U): usize {
                return match (u) { unroll |x| => @sizeOf(@TypeOf(x)) };
            };
            pub const main = fn(): i32 {
                return @intCast(i32, size(U{ .small = 1 }) * 100 + size(U{ .wide = 2 }) * 10 +
                                     size(.none));
            };
        )") == 180);
    }

    SECTION("a payload written in place") {
        CHECK(helpers::compile_and_run(R"(
            const U = union(enum) { a: i32, b: i64 };
            pub const main = fn(): i32 {
                let mut u = U{ .b = 4 };
                match (u) { unroll |&mut x| => x = x * 10 }
                return match (u) { .a(|v|) => v, .b(|v|) => @intCast(i32, v) };
            };
        )") == 40);
    }

    SECTION("a bool and a small integer") {
        CHECK(helpers::compile_and_run(R"(
            const pick = fn(comptime b: bool): i32 { return if comptime (b) 1 else 2; };
            const scale = fn(comptime n: u2): i32 { return @as(i32, n) * 2; };
            const f = fn(b: bool, n: u2): i32 {
                return match (b) { unroll |x| => pick(x) } * 10 +
                       match (n) { 0 => 5, unroll |x| => scale(x) };
            };
            pub const main = fn(): i32 { return f(false, 3) + f(true, 0); };
        )") == 41);
    }

    SECTION("an integer wider than the unroll limit once it is raised") {
        CHECK(helpers::compile_and_run(R"(
            const half = fn(comptime n: u9): i32 { return @as(i32, n) / 2; };
            const f = fn(n: u9): i32 {
                @setEvalUnrollLimit(512);
                return match (n) { unroll |x| => half(x) };
            };
            pub const main = fn(): i32 { return f(511) - f(300); };
        )") == 105);
    }

    SECTION("at compile time") {
        CHECK(helpers::compile_and_run(std::string{weights} + R"(
            const W = match comptime (Color.blue) { .red => 0, unroll |x| => weight(x) };
            pub const main = fn(): i32 { return W; };
        )") == 3);
    }
}

TEST_CASE("An unroll arm is one capture, after the arms it completes") {
    constexpr auto ILLEGAL{sema::error::ILLEGAL_MATCH_PATTERN};
    const auto     rejected{[](std::string_view body, sema::error code) {
        return helpers::raised(std::string{R"(
            const Color = enum { red, green, blue };
            const Open = enum : u8 { a, b, _ };
            const U = union(enum) { a: i32, b: i64 };
            pub const main = fn(): i32 {
                let c: Color = .red;
                let o: Open = .a;
                let u = U{ .a = 1 };
                let wide: u16 = 3;
                let nine: u9 = 3;
                )"} + std::string{body} +
                                   "\n};",
                               code);
    }};

    CHECK(rejected("return match (c) { unroll |&x| => 0 };", sema::error::ILLEGAL_RVALUE_CAPTURE));
    CHECK(rejected("return match (o) { unroll |x| => 0 };", ILLEGAL));
    CHECK(rejected("return match (wide) { unroll |x| => 0 };", ILLEGAL));
    CHECK(rejected("{ @setEvalUnrollLimit(512); } return match (nine) { unroll |x| => 0 };",
                   ILLEGAL));
    CHECK(rejected("return match (.{ c, u }) { unroll |x| => 0 };", ILLEGAL));
    CHECK(rejected("return match (1.5) { unroll |x| => 0 };", ILLEGAL));

    const auto parse_fails{[](std::string_view arms) {
        const auto     source{std::string{"pub const main = fn(): i32 { let c = 1; return match "
                                          "(c) { "} +
                              std::string{arms} + " }; };"};
        syntax::parser parser{source};
        parser.enable_default_wrappers();
        ghoti::arena arena;
        ast::AST     ast;
        return !parser.consume(ast, arena).empty();
    }};
    CHECK(parse_fails("unroll |x| if x > 0 => 0"));
    CHECK(parse_fails("unroll |x|, 1 => 0"));
    CHECK(parse_fails("unroll _ => 0"));
    CHECK(parse_fails("unroll |.a(|x|)| => 0"));
    CHECK(parse_fails("_ => 1, unroll |x| => 0"));
}

} // namespace ghoti::tests
