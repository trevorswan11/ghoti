#include <filesystem>
#include <string>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/module/file_loader.hh"
#include "compiler/module/stdlib.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"

namespace ghoti::tests {

namespace {

// The shipped std, diffed with `std` registered as the driver registers it
[[nodiscard]] auto diff_std(const std::filesystem::path&      root,
                            const helpers::pipeline_settings& settings) -> helpers::uir_check {
    mod::file_loader                                    loader;
    const std::pair<std::string, std::filesystem::path> std_lib{"std", UNWRAP(mod::find_stdlib())};
    auto outcome{helpers::check_program(loader, root, settings, {&std_lib, 1})};
    return outcome;
}

// The same GIR, or the same effects with values computed in another place
[[nodiscard]] auto builds(const helpers::uir_check& outcome) -> bool { return outcome.built; }

} // namespace

TEST_CASE("std's tests analyze alike in both pipelines, with the entry code", "[uir]") {
    // TODO: std's SIMD tests need runtime vectors, which phase 8e analyzes
    const auto outcome{diff_std(UNWRAP(mod::find_stdlib()), {.testing = true, .entry = true})};
    INFO(outcome.detail);
    CHECK(builds(outcome));
}

TEST_CASE("std analyzes alike in both pipelines as a library", "[uir]") {
    const auto outcome{diff_std(UNWRAP(mod::find_stdlib()), {})};
    INFO(outcome.detail);
    CHECK(builds(outcome));
}

} // namespace ghoti::tests
