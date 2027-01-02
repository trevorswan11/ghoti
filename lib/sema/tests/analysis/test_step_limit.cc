#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include <catch2/catch_test_macros.hpp>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// A compile-time count that runs tens of thousands of instructions
constexpr std::string_view LONG_COUNT{R"(
const count = fn(): i32 {
    @setEvalUnrollLimit(10000);
    let mut i: i32 = 0;
    while (i < 5000) { i += 1; }
    return i;
};
pub const total = count();
pub const again = count() + 1;
)"};

[[nodiscard]] auto analyzed(stdx::option<u64> steps, std::string_view source = LONG_COUNT)
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.eval_step_limit = steps});
}

} // namespace

TEST_CASE("A compile-time evaluation past the step limit fails once, at the evaluation") {
    const auto found{analyzed(1'000)};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
}

TEST_CASE("A step limit passed in an arm that never runs is reported by what evaluates next") {
    constexpr std::string_view source{R"(
const Made = fn(comptime n: i32): type {
    @setEvalUnrollLimit(10000);
    let mut i: i32 = 0;
    while (i < n) { i += 1; }
    return [4]u8;
};
const four = fn(): i32 { return 4; };
pub const f = fn(): i32 {
    if (false) { let m: Made(5000) = undefined; _ = m; }
    return comptime four();
};
)"};
    helpers::check_errors<sema::diagnostic>(analyzed(stdx::none, source).errors);
    const auto found{analyzed(1'000, source)};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
    // In `four`, or at the call of it, and not in `Made`
    CHECK(UNWRAP(found.errors[0].get_span()).start.line >= 7);
}

TEST_CASE("Without a step limit the same evaluation finishes") {
    helpers::check_errors<sema::diagnostic>(analyzed(stdx::none).errors);
}

} // namespace ghoti::tests
