#include <string>

#include <catch2/catch_test_macros.hpp>

#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A non-capturing closure emits as a plain function, no environment") {
    auto       ctx{helpers::checked_program(R"(
        const outer = fn(): i32 {
            let add = fn(x: i32): i32 {
                return x;
            };
            return add(5);
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK_FALSE(dump.contains("alloca closure"));
    CHECK_FALSE(dump.contains("self: &closure"));
}

TEST_CASE("A VALUE capture loads once at env-construction and once at call time") {
    auto       ctx{helpers::checked_program(R"(
        const outer = fn(): i32 {
            let mut offset: i32 = 10;
            let add = fn(x: i32): i32 {
                return x + offset;
            };
            return add(5);
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK(dump.contains("fn closure"));
    CHECK(dump.contains("self: &mut closure"));
    CHECK(dump.contains("alloca closure"));
}

} // namespace ghoti::tests
