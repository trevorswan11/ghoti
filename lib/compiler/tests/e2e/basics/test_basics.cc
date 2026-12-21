#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Pure noop function with loops") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): void {
            let a = [_]i32{};
            for (a) |_| {}
            while (false) {}
            do {} while (false);
            loop { break; }
        };
    )") == 0);
}

TEST_CASE("compound assignment operators use their own operator, not +") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 20;
            x -= 4;                 // 16
            x *= 3;                 // 48
            x /= 2;                 // 24
            x %= 10;                // 4
            x <<= 3;                // 32
            x >>= 1;                // 16
            x &= 12;                // 16 & 12 == 0
            x |= 1;                 // 1
            x ^= 6;                 // 1 ^ 6 == 7
            return x;
        };
    )") == 7);
}

TEST_CASE("@sizeOf / @bitSizeOf of a function-local type folds") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Pair = struct { a: i32, b: i32 };
            const Small = packed struct { x: u3, y: u5 };
            if (@sizeOf(Pair) != 8) { return 1; }
            if (@sizeOf(Small) != 1 or @bitSizeOf(Small) != 8) { return 2; }
            let mut p: Pair = .{ .a = 3, .b = 4 };
            return p.a + p.b + @intCast(i32, @sizeOf(Pair));
        };
    )") == 15);
}

TEST_CASE("Forward references and mutual recursion resolve") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { return pick(is_even(10)); };
        const pick = fn(b: bool): i32 { if (b) { return 7; } return 0; };
        const is_even = fn(n: i32): bool {
            if (n == 0) { return true; }
            return is_odd(n - 1);
        };
        const is_odd = fn(n: i32): bool {
            if (n == 0) { return false; }
            return is_even(n - 1);
        };
    )") == 7);
}

TEST_CASE("deferred @compileError allows unreferenced decls to still compile") {
    CHECK(helpers::compile_and_run(R"(
        pub const BROKEN = @compileError("port this C macro by hand");
        pub const main = fn(): i32 { return 42; };
    )") == 42);
}

TEST_CASE("Module-scope `const P = @ptrFromInt(...)` materializes cleanly") {
    const auto exit_code{helpers::compile_and_run(R"(
        const P: ^mut opaque = @ptrFromInt(^mut opaque, 0x1000uz);
        pub const main = fn(): i32 {
            let addr = @intFromPtr(P);
            return if (addr == 0x1000uz) 7 else 0;
        };
    )")};
    CHECK(exit_code == 7);
}

TEST_CASE("Operators report the operands they can't take") {
    CHECK(helpers::raised(
        "const f = fn(): i32 { let x: i64 = 3; return if (@intCast(x) == 3) 1 else 0; };",
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const V = @Vector(2, u32);
        const f = fn(): void { let mut v: V = .{ 1, 2 }; v[0] = 3; const w = -v; };
    )",
                          sema::error::OPERATOR_TYPE_MISMATCH));
    CHECK(helpers::raised("const g: i32 = 1; const f = fn(): void { const p = ^mut g; };",
                          sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("Compile-time pointers made from integers compare by address") {
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): i32 {
            const p: ^i32 = @ptrFromInt(^i32, 16);
            const q: ^i32 = @ptrFromInt(^i32, 32);
            return if (p != q and p == p) 1 else 0;
        };
        const v = t();
        pub const main = fn(): i32 { return v; };
    )") == 1);
}

} // namespace ghoti::tests
