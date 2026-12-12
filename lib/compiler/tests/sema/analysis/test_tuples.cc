#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The first error of kind `code` that analyzing `src` reports
[[nodiscard]] auto first_error(std::string_view src, sema::error code)
    -> stdx::option<sema::diagnostic> {
    auto       found{helpers::analysis_diagnostics(src)};
    const auto at{std::ranges::find_if(
        found.errors, [&](const sema::diagnostic& d) { return d.get_error() == code; })};
    if (at == found.errors.end()) { return stdx::none; }
    return *at;
}

} // namespace

TEST_CASE("a tuple type is rejected as not supported yet") {
    const auto d{first_error(R"(
const Pair = struct { i32, bool };
pub const main = fn(): i32 { return 0; };
)",
                             sema::error::FEATURE_NOT_SUPPORTED)};
    REQUIRE(d);
    CHECK(d->get_message() == "Tuple types are not supported yet");

    CHECK(first_error(R"(
const first = fn(t: struct { i32, bool }): i32 { return 0; };
pub const main = fn(): i32 { return 0; };
)",
                      sema::error::FEATURE_NOT_SUPPORTED));
}

} // namespace ghoti::tests
