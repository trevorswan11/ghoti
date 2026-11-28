#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/context.hh"
#include "helpers/uir_sema.hh"

namespace ghoti::tests {

namespace {

// Checks `source` as a build in `mode`, with runtime safety as that mode implies
auto check_clean_in_mode(std::string_view source, sema::optimize_mode mode) -> void {
    const auto outcome{
        helpers::check_source(source,
                              {.runtime_safety = mode == sema::optimize_mode::DEBUG ||
                                                 mode == sema::optimize_mode::RELEASE_SAFE,
                               .build_mode     = mode})};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

} // namespace

TEST_CASE("@optimizeMode() and @runtimeSafety() fold to the build's mode") {
    check_clean_in_mode(R"(
        comptime {
            @assert(@optimizeMode() == .debug);
            @assert(@optimizeMode() == builtin.OptimizeMode.debug);
            @assert(@runtimeSafety());
        }
    )",
                        sema::optimize_mode::DEBUG);
    check_clean_in_mode(R"(
        comptime {
            @assert(@optimizeMode() == .release_fast);
            @assert(!@runtimeSafety());
        }
    )",
                        sema::optimize_mode::RELEASE_FAST);
    check_clean_in_mode(R"(
        comptime {
            @assert(@optimizeMode() == .release_safe);
            @assert(@runtimeSafety());
        }
    )",
                        sema::optimize_mode::RELEASE_SAFE);
}

TEST_CASE("`optimize` and `safety` are @cfg names") {
    constexpr std::string_view source{R"(
        @cfg (optimize == .debug) {
            let level = 0;
        } else @cfg (optimize == .release_small) {
            let level = 2;
        } else {
            let level = 1;
        }
        @cfg (safety) {
            let checked = true;
        } else {
            let checked = false;
        }
        const tag = @cfgValue(safety);
    )"};
    check_clean_in_mode(
        fmt::format("{}\ncomptime {{ @assert(level == 0 and checked and tag); }}", source),
        sema::optimize_mode::DEBUG);
    check_clean_in_mode(
        fmt::format("{}\ncomptime {{ @assert(level == 2 and !checked and !tag); }}", source),
        sema::optimize_mode::RELEASE_SMALL);
    check_clean_in_mode(fmt::format("{}\ncomptime {{ @assert(level == 1 and checked); }}", source),
                        sema::optimize_mode::RELEASE_SAFE);
}

TEST_CASE("An attribute argument can depend on the build mode") {
    check_clean_in_mode(R"(
        @[inline(if (@optimizeMode() == .debug) .never else .always)]
        const f = fn(x: i32): i32 { return x; };
        pub const main = fn(): i32 { return f(0); };
    )",
                        sema::optimize_mode::RELEASE_FAST);
}

} // namespace ghoti::tests
