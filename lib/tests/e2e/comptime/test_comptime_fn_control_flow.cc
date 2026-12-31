#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("a `comptime fn`'s unfoldable early-return condition doesn't get skipped") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const len_eq = fn(a: []u8, b: []u8): bool {
            if (a.len != b.len) return false;
            return true;
        };

        test "differing-length slices are not len_eq" {
            @expect(!len_eq("abcdefg", "abcdef"));
        }

        test "same-length, same-content slices are len_eq" {
            @expect(len_eq("abcdef", "abcdef"));
        }
    )") == 0);
}

TEST_CASE("`eql`-shaped comptime fn: early length mismatch and content mismatch both fold "
          "correctly") {
    CHECK(helpers::compile_and_run_tests(R"(
        pub const eql = fn(comptime T: type, a: []T, b: []T): bool {
            if (a.len != b.len) return false;
            if (a.len == 0) return true;
            if (@typeInfo(T) != .float and a.ptr == b.ptr) return true;
            for (a, b) |a_elem, b_elem| {
                if (a_elem != b_elem) return false;
            }
            return true;
        };

        test "eql over bytes" {
            @expect(eql(u8, "abcd", "abcd"));
            @expect(!eql(u8, "abcdef", "abZdef"));
            @expect(!eql(u8, "abcdefg", "abcdef"));
        }
    )") == 0);
}

TEST_CASE("the same `eql`-shaped comptime fn also folds at COMPILE TIME under `if comptime` "
          "(not just when run as a regular call)") {
    CHECK(helpers::compile_and_run(R"(
        const eql = fn(comptime T: type, a: []T, b: []T): bool {
            if (a.len != b.len) return false;
            if (a.len == 0) return true;
            if (@typeInfo(T) != .float and a.ptr == b.ptr) return true;
            for (a, b) |a_elem, b_elem| {
                if (a_elem != b_elem) return false;
            }
            return true;
        };
        pub const main = fn(): i32 {
            if comptime (eql(u8, "abcd", "abcd")) {} else { @compileError("expected equal"); }
            if comptime (eql(u8, "abcd", "abZd")) { @compileError("expected not equal"); }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A compile-time call that returns early has the loop it didn't reach taken as filling") {
    CHECK(helpers::compile_and_run(R"(
        const copied = fn(comptime n: usize, value: []u8): builtin.Option([n]u8) {
            if (value.len != n) return .none;
            let mut out: [n]u8 = undefined;
            for (value, 0..) |item, i| { out[i] = item; }
            return .some(out);
        };
        const SHORT = copied(3, "abcd").is_none();
        const FULL = copied(4, "abcd").unwrap();
        pub const main = fn(): i32 { return if (SHORT) FULL[3] else 0; };
    )") == 'd');
}

TEST_CASE("A compile-time call still reads nothing it left without a value") {
    CHECK(helpers::raised("const f = fn(v: []u8): [3]u8 { let mut out: [3]u8 = undefined;"
                          "if (v.len == 9) { for (0..3) |i| { out[i] = 1; } } return out; };"
                          "const A = f(\"abcd\"); pub const main = fn(): i32 { return A[0]; };",
                          sema::error::READ_OF_UNDEFINED));
}

} // namespace ghoti::tests
