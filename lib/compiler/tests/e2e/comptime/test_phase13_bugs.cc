#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`and` and `or` read a `&bool` side through the reference") {
    CHECK(helpers::compile_and_run(R"(
        const both = fn(r: &bool, x: bool): bool { return r and x; };
        const either = fn(x: bool, r: &bool): bool { return x or r; };
        pub const main = fn(): i32 {
            const t = true;
            const f = false;
            let mut out: i32 = 0;
            if (both(&t, true)) { out += 1; }
            if (!both(&f, true)) { out += 2; }
            if (either(false, &t)) { out += 4; }
            return out;
        };
    )") == 7);
}

TEST_CASE("A local `const` takes its declared type before it must be known") {
    CHECK(helpers::compile_and_run(R"(
        const sq = fn(x: i32): i32 { return x * x; };
        pub const main = fn(): i32 {
            const p: ^fn(x: i32): i32 = ^sq;
            comptime { @assert(p(3) == 9, "p"); }
            return p(2);
        };
    )") == 4);
}

TEST_CASE("A local `const` of an untyped `.{ ... }` has the type its values make") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const x = .{ .a = 1, .b = 2 };
            const y = .{ 3, 4 };
            comptime { @assert(x.b == 2 and y.1 == 4, "known"); }
            return x.a + y.0 - 4;
        };
    )") == 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const x: [2]i32 = .{ 1, 2 };
            comptime { @assert(x[1] == 2, "x"); }
            return x[0];
        };
    )") == 1);
}

TEST_CASE("An unlabeled `break` leaves the innermost loop, never a labeled block") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            while (n < 10) {
                if (blk: { if (n == 3) break; break :blk true; }) { n += 1; }
            }
            return n;
        };
    )") == 3);
    CHECK(helpers::raised("const f = fn(): void { blk: { break; } };",
                          sema::error::ILLEGAL_CONTROL_FLOW));
}

TEST_CASE("A compile-time match on an undefined value is an error") {
    CHECK(helpers::raised(R"(
        const E = enum { a, b };
        const v = comptime blk: { const e: E = undefined; break :blk match (e) { .a => 1, _ => 2 }; };
        const w = v;
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A `comptime let mut` set to a bare `undefined` asks for a type") {
    CHECK(helpers::raised(R"(
        comptime let mut x = undefined;
        comptime { x = 3; }
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(
        "const f = fn(): void { comptime let mut x = undefined; comptime { x = 3; } };",
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32 };
        pub const main = fn(): i32 { comptime let mut x: S = undefined; x = .{ .a = 3 }; return x.a; };
    )") == 3);
}

TEST_CASE("Calling a returned `impl Fn` checks the call, not the function that made it") {
    CHECK(helpers::compile_and_run(R"(
        const mk = fn(n: i32): impl Fn(x: i32): i32 {
            return fn(x: i32): i32 { return x + n; };
        };
        pub const main = fn(): i32 {
            let g = mk(3);
            return mk(3)(1) + g(2);
        };
    )") == 4 + 5);
}

TEST_CASE("Writing through a pointer to a module-level `comptime let mut` in a `comptime` block") {
    CHECK(helpers::compile_and_run(R"(
        comptime let mut buf: [2]i32 = .{ 1, 2 };
        comptime { const p = ^mut buf; p[0] += 1; }
        pub const main = fn(): i32 { return buf[0]; };
    )") == 2);
}

} // namespace ghoti::tests
