#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view TWO_POINTERS{"const S = packed struct { p1: ^u8, p2: ^u8, tail: u1 };"};

} // namespace

TEST_CASE("packed struct pointer field sizing uses the real 32-bit target pointer width") {
    helpers::expect_accepted(TWO_POINTERS, {}, "armv7-unknown-linux-gnueabihf");
}

TEST_CASE("packed struct pointer field sizing still rejects an over-wide struct on a 64-bit "
          "target") {
    const auto found{helpers::analysis_diagnostics(TWO_POINTERS, {}, "x86_64-unknown-linux-gnu")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::ILLEGAL_PACKED_FIELD);
}

} // namespace ghoti::tests
