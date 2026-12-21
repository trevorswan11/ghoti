#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("an in-range integer casts to an exhaustive enum and passes the guard") {
    CHECK(helpers::compile_and_run(R"(
        const Color = enum : i32 { red, green, blue };

        pub const main = fn(): i32 {
            let mut n: i32 = 2;
            let c = @fromBackingInt(Color, n);
            return @backingInt(c);
        };
    )") == 2);
}

TEST_CASE("a non-exhaustive enum accepts any underlying value without a guard") {
    CHECK(helpers::compile_and_run(R"(
        const Flags = enum { none, one, two, _ };

        pub const main = fn(): i32 {
            let mut n: i32 = 40;
            let f = @fromBackingInt(Flags, n);
            return @backingInt(f) + 2;
        };
    )") == 42);
}

TEST_CASE("explicit discriminants define the valid set for the guard") {
    CHECK(helpers::compile_and_run(R"(
        const Code = enum : i32 { ok, retry, fatal };

        pub const main = fn(): i32 {
            let mut n: i32 = 1;
            let c = @fromBackingInt(Code, n);
            return @backingInt(c);
        };
    )") == 1);
}

} // namespace ghoti::tests
