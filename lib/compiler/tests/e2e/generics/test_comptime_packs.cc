#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A `comptime` pack knows every element at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Level = enum { fast, small, safe };
        const count = fn(comptime xs...): usize { return xs.len; };
        const first_big = fn(comptime xs...): i32 {
            comptime { @assert(xs[0] > 1 << 40, "big"); }
            return @intCast(i32, xs[1]);
        };
        const levels = fn(comptime xs...): i32 {
            let mut out: i32 = 0;
            unroll for (xs) |x| {
                const l: Level = x;
                out = out * 10 + @intCast(i32, @backingInt(l));
            }
            return out;
        };
        const sum = fn(comptime xs...): comptime_int {
            if comptime (xs.len == 0) { return 0; } else { return xs[0] + sum(xs[1..]...); }
        };
        const sizes = fn(comptime xs...): usize { return @sizeOf(xs[0]) + @sizeOf(xs[1]); };
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            if (count(1, .a, i32) == 3) { out += 1; }
            if (first_big(1 << 50, 7) == 7) { out += 2; }
            if (levels(.safe, .fast, .small) == 201) { out += 4; }
            if (sum(1, 2, 3) == 6) { out += 8; }
            if (sizes(u8, u32) == 5) { out += 16; }
            return out;
        };
    )") == 1 + 2 + 4 + 8 + 16);
}

TEST_CASE("Each set of `comptime` pack values is its own instance") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(comptime xs...): i32 { return xs[0] * 10 + xs.len; };
        pub const main = fn(): i32 { return pick(1) + pick(2, 0) + pick(2, 0); };
    )") == 11 + 22 + 22);
}

TEST_CASE("A `comptime` pack takes only arguments known at compile time") {
    CHECK(helpers::raised(R"(
        const pick = fn(comptime xs...): i32 { return xs[0]; };
        const g = fn(r: i32): i32 { return pick(r); };
        pub const main = fn(): i32 { return g(3); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
