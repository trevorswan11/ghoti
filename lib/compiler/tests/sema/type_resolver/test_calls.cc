#include <catch2/catch_test_macros.hpp>

#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A plain function still satisfies a fn(T): U generic parameter") {
    helpers::expect_accepted(R"(
        const apply = fn(comptime T: type, val: T, func: fn(x: T): T): T {
            return func(val);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        const test_fn = fn(): i32 {
            return apply(i32, 5, double_it);
        };
    )");
}

TEST_CASE("A capturing closure satisfies a fn(T): U generic parameter") {
    helpers::expect_accepted(R"(
        const apply = fn(comptime T: type, val: T, func: fn(x: T): T): T {
            return func(val);
        };

        const test_fn = fn(): i32 {
            let mut offset: i32 = 10;
            let add_offset = fn(x: i32): i32 {
                return x + offset;
            };
            return apply(i32, 5, add_offset);
        };
    )");
}

TEST_CASE("A non-generic-looking function with a plain fn(...) parameter still accepts a closure") {
    helpers::expect_accepted(R"(
        const apply_once = fn(func: fn(n: i32): i32): i32 {
            return func(5);
        };

        const test_fn = fn(): i32 {
            let mut offset: i32 = 10;
            let add_offset = fn(x: i32): i32 {
                return x + offset;
            };
            return apply_once(add_offset);
        };
    )");
}

TEST_CASE("A non-generic-looking function with a plain fn(...) parameter still accepts a "
          "plain function") {
    helpers::expect_accepted(R"(
        const apply_once = fn(func: fn(n: i32): i32): i32 {
            return func(5);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        const test_fn = fn(): i32 {
            return apply_once(double_it);
        };
    )");
}

} // namespace ghoti::tests
