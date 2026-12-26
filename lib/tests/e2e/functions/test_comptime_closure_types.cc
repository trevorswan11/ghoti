#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

constexpr auto MAKE_ADDER{R"(
    const mk = fn(n: i32): impl Fn(x: i32): i32 {
        return fn(x: i32): i32 { return x + n; };
    };
)"};

} // namespace

TEST_CASE("A closure returned by a compile-time call has the runtime closure's type") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        const g = mk(3);
        pub const main = fn(): i32 {
            let h = mk(4);
            return g(1) + h(1);
        };
    )") == 4 + 5);
}

TEST_CASE("A local `const` holds a closure made at compile time") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        pub const main = fn(): i32 {
            const g = mk(3);
            return g(1);
        };
    )") == 4);
}

TEST_CASE("A compile-time closure is called at compile time") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        const v = mk(3)(10);
        pub const main = fn(): i32 { return v; };
    )") == 13);
}

TEST_CASE("`@TypeOf` a compile-time closure names the runtime closure type") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        const T = @TypeOf(mk(0));
        pub const main = fn(): i32 {
            let h: T = mk(4);
            const g: T = mk(3);
            return g(1) + h(1);
        };
    )") == 4 + 5);
}

TEST_CASE("A struct field typed by a closure holds compile-time and runtime closures") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        const S = struct { f: @TypeOf(mk(0)) };
        const s = S{ .f = mk(7) };
        pub const main = fn(): i32 {
            let r = S{ .f = mk(1) };
            return s.f(1) + r.f(1);
        };
    )") == 8 + 2);
}

TEST_CASE("A closure field of a local struct is called through its environment") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let k: i32 = 2;
            let c = fn(x: i32): i32 { return x + k; };
            const S = struct { f: @TypeOf(c) };
            let s = S{ .f = c };
            return s.f(1);
        };
    )") == 3);
}

TEST_CASE("A compile-time closure erases to `fn` at compile time and at runtime") {
    CHECK(helpers::compile_and_run(R"(
        const mk = fn(n: i32): impl Fn(x: i32): i32 {
            return fn(x: i32): i32 { return x * n; };
        };
        const apply = fn(f: dyn Fn(x: i32): i32, v: i32): i32 { return f(v); };
        const r = apply(mk(3), 4);
        pub const main = fn(): i32 { return r + apply(mk(2), 5); };
    )") == 12 + 10);
}

TEST_CASE("A compile-time closure passed to a `comptime` parameter") {
    CHECK(helpers::compile_and_run(R"(
        const mk = fn(n: i32): impl Fn(x: i32): i32 {
            return fn(x: i32): i32 { return x - n; };
        };
        const run = fn(comptime f: auto, v: i32): i32 { return f(v); };
        pub const main = fn(): i32 { return run(mk(2), 10) + run(mk(1), 10); };
    )") == 8 + 9);
}

TEST_CASE("A compile-time closure captures another closure") {
    CHECK(helpers::compile_and_run(std::string{MAKE_ADDER} + R"(
        const twice = fn(n: i32): impl Fn(x: i32): i32 {
            let f = mk(n);
            return fn(x: i32): i32 { return f(f(x)); };
        };
        const t = twice(3);
        pub const main = fn(): i32 {
            let u = twice(1);
            return t(0) + u(0);
        };
    )") == 6 + 2);
}

TEST_CASE("A compile-time closure listing a copy keeps its closure type") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const mk = fn(p: P): impl Fn(x: i32): i32 {
            return fn(x: i32): i32 |p| { return x + p.a * p.b; };
        };
        const g = mk(.{ .a = 2, .b = 5 });
        pub const main = fn(): i32 {
            let h = mk(.{ .a = 1, .b = 1 });
            return g(1) + h(1);
        };
    )") == 11 + 2);
}

TEST_CASE("A closure borrowing a struct at compile time reads it through its environment") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const use = fn(p: P): i32 {
            let c = fn(x: i32): i32 { return x + p.a * p.b; };
            return c(1) + c(2);
        };
        const k = use(.{ .a = 2, .b = 3 });
        pub const main = fn(): i32 { return k + use(.{ .a = 1, .b = 1 }); };
    )") == 15 + 5);
}

TEST_CASE("A closure in a `comptime` block captures a block local") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const v = comptime blk: {
                let k: i32 = 4;
                const c = fn(x: i32): i32 { return x + k; };
                break :blk c(1);
            };
            return v;
        };
    )") == 5);
}

TEST_CASE("A local type's methods are named apart for each compile-time call that makes it") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            const S = struct {
                f: i32,
                const g = fn(x: i32): i32 { return x + 1; };
            };
            let s = S{ .f = p };
            return S.g(s.f);
        };
        const k = f(1);
        const j = f(2);
        pub const main = fn(): i32 { return k + j + f(3); };
    )") == 2 + 3 + 4);
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i63 {
            const S = struct {
                f: @TypeOf(p),
                const g = fn(x: @TypeOf(p)): @TypeOf(p) { return x + 1; };
            };
            let s = S{ .f = p };
            return S.g(s.f);
        };
        const k = f(1);
        pub const main = fn(): i32 { return @intCast(f(3) + k); };
    )") == 4 + 2);
}

} // namespace ghoti::tests
