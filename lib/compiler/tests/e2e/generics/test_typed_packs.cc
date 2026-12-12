#include <algorithm>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A typed pack takes any number of arguments, each coerced to its type") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(r: i64...): i64 {
            let mut total: i64 = 0;
            unroll for (r) |x| { total += x; }
            return total;
        };
        const sum_of = fn(comptime T: type, r: T...): T {
            let mut total: T = 0;
            unroll for (r) |x| { total += x; }
            return total;
        };
        const forward = fn(rest...): i64 { return sum(rest...); };

        pub const main = fn(): i32 {
            const big: i64 = 1 << 40;
            const small: u8 = 4;
            let a = sum(1, 2, 3);
            let b = sum(big, 5) - big;
            let c = sum();
            let d = sum_of(u8, 1, 2, 3);
            let e = forward(1, small);
            return @intCast(a + b + c + @as(i64, d) + e);
        };
    )") == 6 + 5 + 0 + 6 + 5);
}

TEST_CASE("A typed pack rejects an argument that doesn't coerce, naming its position") {
    const auto mismatch{helpers::type_check_diags(
        "const sum = fn(r: i64...): i64 { return @intCast(r.len); };\n"
        "pub const main = fn(): i32 { _ = sum(1, true, 3); return 0; };\n")};
    CHECK(std::ranges::contains(mismatch.codes, sema::error::TYPE_MISMATCH));
    CHECK(mismatch.message_contains("Argument 2 of type 'bool'"));

    CHECK(helpers::raised("const sum = fn(r: u8...): u8 { return 0; };\n"
                          "pub const main = fn(): i32 { _ = sum(1, 300); return 0; };\n",
                          sema::error::LITERAL_OUT_OF_RANGE));
}

TEST_CASE("A pack of types binds each type, and rejects a value") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(comptime Ts: type...): usize { return Ts.len; };
        const sizes = fn(comptime Ts: type...): usize {
            let mut total: usize = 0;
            unroll for (Ts) |T| { total += @sizeOf(T); }
            return total;
        };
        pub const main = fn(): i32 { return @intCast(count(i32, bool, u8) * 10 + sizes(u16, u8)); };
    )") == 33);
    CHECK(helpers::raised("const count = fn(comptime Ts: type...): usize { return Ts.len; };\n"
                          "pub const main = fn(): i32 { _ = count(i32, 5); return 0; };\n",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A type constructor over a pack of types makes one type per type list") {
    CHECK(helpers::compile_and_run(R"(
        const Many = fn(comptime Ts: type...): type {
            return struct {
                first: Ts[0],
                pub const len = Ts.len;
                pub const size = fn(): usize {
                    let mut total: usize = 0;
                    unroll for (Ts) |T| { total += @sizeOf(T); }
                    return total;
                };
            };
        };
        pub const main = fn(): i32 {
            const A = Many(u8, u32);
            const B = Many(u8, u32);
            const C = Many(bool);
            if (A != B) return 100;
            if (A == C) return 101;
            let a = A{ .first = 7 };
            return @intCast(A.len * 10 + A.size() + C.size() + a.first);
        };
    )") == 20 + 5 + 1 + 7);
}

} // namespace ghoti::tests
