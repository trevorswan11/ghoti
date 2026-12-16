#include <sstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/context.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("`--comptime-seed` takes a number in decimal or hex, or draws one for `random`") {
    std::ostringstream err;
    CHECK(UNWRAP(cmd::build::comptime_seed_of("", err)) == sema::DEFAULT_COMPTIME_SEED);
    CHECK(UNWRAP(cmd::build::comptime_seed_of("42", err)) == 42);
    CHECK(UNWRAP(cmd::build::comptime_seed_of("0xff", err)) == 255);
    CHECK(err.str().empty());

    // A drawn seed is printed, so the build can be repeated with it
    const auto drawn{UNWRAP(cmd::build::comptime_seed_of("random", err))};
    CHECK(err.str().contains(fmt::format("--comptime-seed {}", drawn)));

    std::ostringstream bad;
    const auto         invalid{cmd::build::comptime_seed_of("soon", bad)};
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error() == clap::error::INVALID_COMPTIME_SEED);
    CHECK(bad.str().contains("invalid compile-time seed 'soon'"));
}

} // namespace ghoti::tests
