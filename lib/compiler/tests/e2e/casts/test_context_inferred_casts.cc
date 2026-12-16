#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Context-inferred 1-argument casts runtime execution") {
    SECTION("1-arg @intCast in 5 contexts") {
        CHECK(helpers::compile_and_run(R"(
            const Point = struct {
                x: i32,
                y: i32,
            };

            const add = fn(a: i32, b: i32): i32 {
                return a + b;
            };

            const compute = fn(n: usize): i32 {
                let mut a: i32 = @intCast(n);
                a = @intCast(n + 10UZ);

                let pt = Point{
                    .x = @intCast(n),
                    .y = @intCast(n * 2UZ),
                };

                let res: i32 = add(@intCast(n), @intCast(n + 5UZ));
                return a + pt.y + res;
            };

            pub const main = fn(): i32 {
                return compute(5UZ);
            };
        )") == 40);
    }

    SECTION("1-arg @as in return and init") {
        CHECK(helpers::compile_and_run(R"(
            const widen = fn(x: i32): i64 {
                let a: i64 = @as(x);
                return @as(a + 1);
            };

            pub const main = fn(): i32 {
                let r: i64 = widen(41);
                return @intCast(i32, r);
            };
        )") == 42);
    }

    SECTION("1-arg @bitCast in return and init") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut u: u32 = @bitCast(-42i32);
                let mut s: i32 = @bitCast(u);
                return s + 42;
            };
        )") == 0);
    }
}

TEST_CASE("Context-inferred 1-argument @intCast out-of-range traps", "[.panic]") {
    SECTION("1-arg @intCast narrowing overflow traps") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut a: i64 = 3000000000;
                let mut b: i32 = @intCast(a);
                return b;
            };
        )") != 0);
    }

    SECTION("1-arg @intCast negative to unsigned traps") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut a: i32 = -1;
                let mut b: u32 = @intCast(a);
                return @intCast(i32, b);
            };
        )") != 0);
    }
}

TEST_CASE("An `if` arm's inferred cast takes the type the `if` is used as (#861)") {
    // The slice's bounds check opens segments before the `if`
    constexpr std::string_view prelude{R"(
        let n: usize = 2;
        let mut buf: [2]mut u8 = .{ 1, 2 };
        let ms: []mut u8 = buf[0..];
    )"};
    const auto                 run{[&](std::string_view body) {
        return helpers::compile_and_run("pub const main = fn(): i32 {" + std::string{prelude} +
                                        std::string{body} + "};");
    }};

    SECTION("A known condition with a range-checked cast verifies") {
        CHECK(run("return if (true) @intCast(ms.len) else 0;") == 2);
        CHECK(run("return if (false) 0 else @intCast(ms.len);") == 2);
    }

    SECTION("A cast beside an untyped number waits for the result type") {
        CHECK(run("let x: u8 = if (ms.len == 2) @intCast(n) else 0; return x;") == 2);
        CHECK(run("let x: u8 = if (ms.len == 3) 7 else @intCast(n); return x;") == 2);
        CHECK(run("let x: u8 = (if (ms.len == 2) @intCast(n) else 0) + 1; return x;") == 3);
        CHECK(run("return (if (ms.len == 2) @intCast(n) else 0) + 1;") == 3);
    }

    SECTION("The arm's range check still traps") {
        CHECK(run("let x: u8 = if (true) @intCast(ms.len + 300) else 0; return x;") != 0);
    }
}

TEST_CASE("`@ptrFromInt` takes its pointer type from context when it isn't written (#1028)") {
    CHECK(helpers::compile_and_run(R"(
        const at = fn(comptime T: type, base: ^mut T, index: usize): ^mut T {
            const ZST = @sizeOf(T) == 0;
            let ptr: ^mut T = if comptime (ZST) @ptrFromInt(index + 1) else base + index;
            return ptr;
        };

        pub const main = fn(): i32 {
            let mut values = [_]mut i32{ 3, 4, 5 };
            let address: usize = @intFromPtr(^mut values[1]);
            let p: ^mut i32 = @ptrFromInt(address);
            let q: ^mut i32 = @ptrFromInt(^mut i32, address);
            if (p != q) return 1;
            return *p + *at(i32, ^mut values[0], 2);
        };
    )") == 9);
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let address: usize = 16;
            const p = @ptrFromInt(address);
            _ = p;
            return 0;
        };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("Casts and atomics leave out the type when context or their operands give it (#1050)") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const v = fn(&self): i32; };
        const T = struct { a: i32, b: i32 };
        impl N for T { pub const v = fn(&self): i32 { return self.a; }; }
        const back = fn(w: &dyn N): i32 {
            let t: builtin.Option(&T) = @dynCast(w);
            return t.unwrap().a + t.unwrap().b;
        };

        pub const main = fn(): i32 {
            let mut x: u32 = 7;
            let loose: ^align(1) u32 = ^x;
            let tight: ^u32 = @alignCast(loose);
            let bytes: ^u8 = @ptrCast(tight);
            if (*bytes != 7) return 1;

            let mut counter: i32 = 10;
            let before = @atomicRmw(^mut counter, .add, 5, .seq_cst);
            let now = @atomicLoad(^counter, .acquire);
            let mut seen: i32 = 0;
            let swapped = @cmpxchgStrong(^mut counter, 15, 20, .seq_cst, .relaxed, ^mut seen);
            if (!swapped or before != 10 or now != 15) return 2;

            let a: f32 = 2.0;
            let fused = @mulAdd(a, 3.0, 1.0);
            if (fused != 7.0) return 3;

            let mut obj = T{ .a = 20, .b = 2 };
            return back(&obj) + counter;
        };
    )") == 42);
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let x: u32 = 7;
            let p = @ptrCast(^x);
            _ = p;
            return 0;
        };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("pub const main = fn(): i32 { let v = @mulAdd(2.0, 3.0, 1.0); "
                          "_ = v; return 0; };",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
