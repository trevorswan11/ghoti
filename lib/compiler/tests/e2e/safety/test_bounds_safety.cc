#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("A negative signed index traps instead of reading before the array", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let b = [_]i32{ 71, 72, 73, 74 };
            let a = [_]i32{ 11, 12, 13 };
            let mut i: i32 = -4;
            i = i;
            return a[i] + b[0];
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 11, 12, 13 };
            let s: []i32 = a[..];
            let mut i: i8 = -1;
            i = i;
            return s[i];
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a = [3]mut i32{ 11, 12, 13 };
            let mut i: isize = -1;
            i = i;
            a[i] = 99;
            return 0;
        };
    )") != 0);
}

TEST_CASE("An index wider than usize traps instead of being truncated", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 11, 12, 13 };
            let mut w: u128 = 18446744073709551617;
            w = w;
            return a[w];
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 11, 12, 13 };
            let s: []i32 = a[..];
            let mut w: i128 = -18446744073709551615;
            w = w;
            return s[w];
        };
    )") != 0);
}

TEST_CASE("Signed and wide indices in range read their element") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 11, 12, 13 };
            let s: []i32 = a[..];
            let mut i: i8 = 2;
            let mut w: u128 = 1;
            let mut n: i128 = 0;
            i = i;
            w = w;
            n = n;
            return a[i] + s[w] + a[n];
        };
    )") == 13 + 12 + 11);
}

TEST_CASE("An inclusive slice end at the largest usize traps instead of wrapping", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 1, 2, 3 };
            let mut j: usize = 18446744073709551615;
            j = j;
            let s = a[0..=j];
            return @intCast(s.len);
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 1, 2, 3 };
            let t: []i32 = a[..];
            let s = t[0..=18446744073709551615];
            return @intCast(s.len);
        };
    )") != 0);
}

TEST_CASE("An inclusive slice end in range keeps its last element") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 1, 2, 3 };
            let t: []i32 = a[..];
            let mut j: usize = 2;
            j = j;
            let s = a[0..=j];
            let u = t[1..=j];
            return @intCast(s.len * 10 + u.len);
        };
    )") == 32);
}

} // namespace ghoti::tests
