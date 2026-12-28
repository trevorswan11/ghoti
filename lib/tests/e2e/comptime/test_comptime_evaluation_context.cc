#include <algorithm>

#include <catch2/catch_test_macros.hpp>

#include "module/sema/error.hh"

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a comptime block folds calls into functions that take a parameter pack") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const max = fn(a: auto, b: auto, c...): auto {
            let mut largest = if (a > b) a else b;
            unroll for (c) |arg| {
                if (arg > largest) largest = arg;
            }
            return largest;
        };
        pub const count = fn(c...): usize { return c.len; };
        pub const second = fn(c...): auto { return c[1]; };
        pub const forward = fn(a: auto, c...): auto { return max(a, a, c...); };

        test "max" {
            @expect(max(-4, -123, 45, 78, 90, -23) == 90);
            comptime {
                @assert(max(1, 2) == 2);
                @assert(max(-4, -123, 45) == 45);
                @assert(count() == 0);
                @assert(count(1, 2, 3) == 3);
                @assert(second(7, 8, 9) == 8);
                @assert(forward(4, 9, 1) == 9);
            }
        }
    )") == 0);
}

TEST_CASE("a false compile-time assertion over a pack call is reported") {
    helpers::expect_compile_error(R"(
        pub const count = fn(c...): usize { return c.len; };
        test "t" { comptime { @assert(count(1, 2) == 3); } }
    )");
}

TEST_CASE("a condition-less `if comptime` picks its arm from the evaluation context") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const here = fn(): i32 { return if comptime 1 else 2; };
        pub const tally = fn(): i32 {
            let mut n: i32 = 10;
            if comptime { n += 5; }
            return n;
        };
        const AT_COMPILE = here();

        test "context" {
            comptime {
                @assert(here() == 1);
                @assert(tally() == 15);
            }
            comptime in_label: {
                @assert(here() == 1);
            }
            @expect(AT_COMPILE == 1);
            let mut at_runtime = here();
            @expect(at_runtime == 2);
            let mut runtime_tally = tally();
            @expect(runtime_tally == 10);
        }
    )") == 0);
}

TEST_CASE("`if !comptime` picks the other arm of an `if comptime`") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const here = fn(): i32 { return if !comptime 1 else 2; };
        pub const tally = fn(): i32 {
            let mut n: i32 = 10;
            if !comptime { n += 5; }
            return n;
        };
        pub const early = fn(): i32 {
            if !comptime return 1;
            return 2;
        };
        pub const chained = fn(more: bool): i32 {
            return if (more) 3 else if !comptime 1 else 2;
        };

        test "context" {
            comptime {
                @assert(here() == 2);
                @assert(tally() == 10);
                @assert(early() == 2);
                @assert(chained(false) == 2);
            }
            let mut no = false;
            @expect(here() == 1);
            @expect(tally() == 15);
            @expect(early() == 1);
            @expect(chained(no) == 1);
            no = true;
            @expect(chained(no) == 3);
        }
    )") == 0);
    helpers::expect_compile_error(R"(
        const f = fn(): i32 { return if !comptime true else 1; };
        pub const main = fn(): i32 { return f(); };
    )");

    // The compile-time arm is only checked where something evaluates it
    CHECK(helpers::compile_and_run(R"(
        const f = fn(): i32 { return if !comptime 1 else true; };
        pub const main = fn(): i32 { return f(); };
    )") == 1);
    CHECK(helpers::raised(R"(
        const f = fn(): i32 { return if !comptime 1 else true; };
        const known = f();
        pub const main = fn(): i32 { return known; };
    )",
                          sema::error::RETURN_TYPE_MISMATCH));
}

TEST_CASE("both arms of a condition-less `if comptime` are type checked") {
    helpers::expect_compile_error(R"(
        const f = fn(): i32 { return if comptime 1 else true; };
        pub const main = fn(): i32 { return f(); };
    )");
}

TEST_CASE("a comptime function's params read at compile time are implicitly comptime") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const min_cx = fn(a: i32, b: i32): i32 {
            return if comptime (a < b) a else b;
        };
        pub const pick = fn(a: auto, b: auto): auto {
            const smaller = if (a < b) a else b;
            return smaller;
        };
        pub const size_of = fn(x: auto): usize {
            const size = @sizeOf(@TypeOf(x));
            return size;
        };

        test "min_cx" {
            comptime {
                @assert(min_cx(1, 2) == 1);
                @assert(min_cx(-4, -123) == -123);
                @assert(pick(9, 3) == 3);
            }
            @expect(min_cx(3, 4) == 3);
            let mut runtime: i64 = 5;
            @expect(size_of(runtime) == 8);
        }
    )") == 0);
}

TEST_CASE("a runtime argument to an implicitly comptime parameter says why it is comptime") {
    CHECK(helpers::raised(R"(
        pub const min_cx = fn(a: i32, b: i32): i32 {
            return if comptime (a < b) a else b;
        };
        const run = fn(x: i32): i32 { return min_cx(x, 4); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("params of a `let` closure are never inferred compile-time") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let min_rt = fn(a: i32, b: i32): i32 {
                return if comptime (a < b) a else b;
            };
            return min_rt(1, 2);
        };
    )");
}

TEST_CASE("an inferred comptime parameter's error points at the read, suggesting `let`") {
    const auto out{helpers::resolve_diags(R"(
        const Repr = packed struct { lo: u64, hi: u64 };
        pub const to_lo = fn(raw: f128): u64 {
            const repr: Repr = @bitCast(raw);
            return repr.lo;
        };
        const run = fn(x: f128): u64 { return to_lo(x); };
    )")};
    CHECK(out.has_code(sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(out.has_code(sema::error::COMPTIME_EVALUATION_FAILED));

    CHECK(helpers::compile_and_run(R"(
        const Repr = packed struct { lo: u64, hi: u64 };
        const to_lo = fn(raw: u128): u64 {
            let repr: Repr = @bitCast(raw);
            return repr.lo;
        };
        pub const main = fn(): i32 {
            let mut x: u128 = 40;
            x += 2;
            return @intCast(to_lo(x));
        };
    )") == 42);
}

TEST_CASE("assigning to an inferred comptime parameter names the read that inferred it") {
    const auto out{helpers::resolve_diags(R"(
        const step = fn(comptime T: type, value: T): T {
            if comptime (@typeInfo(T).int.bits <= 2) {
                return if comptime (value == 0) 0 else 1;
            } else {
                value -= 1;
                return value;
            }
        };
        const run = fn(): u32 { return step(u32, 3); };
    )")};
    CHECK(std::ranges::contains(out.codes, sema::error::ASSIGNMENT_TO_CONST));
    CHECK(out.has_code(sema::error::ASSIGNMENT_TO_CONST));
}

} // namespace ghoti::tests
