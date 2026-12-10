#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/diagnostic.hh"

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

[[nodiscard]] auto analyzed(stdx::option<u64> steps) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{LONG_COUNT});
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.eval_step_limit = steps});
}

} // namespace

TEST_CASE("A compile-time evaluation past the step limit fails once, at the evaluation") {
    const auto found{analyzed(1'000)};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
    CHECK(found.errors[0].get_message().value_or("").contains("limit of 1000 instructions"));
}

TEST_CASE("Without a step limit the same evaluation finishes") {
    helpers::check_errors<sema::diagnostic>(analyzed(stdx::none).errors);
}

} // namespace ghoti::tests
