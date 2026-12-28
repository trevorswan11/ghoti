#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Types that each hold the one before twice, which takes 2^40 steps to visit one by one
[[nodiscard]] auto nested(std::string_view keyword, std::string_view first) -> std::string {
    std::string source{fmt::format("const S0 = {};\n", first)};
    for (usize i{1}; i <= 40; ++i) {
        source += fmt::format("const S{0} = {2} {{ a: S{1}, b: S{1} }};\n", i, i - 1, keyword);
    }
    return source;
}

} // namespace

TEST_CASE("A type nested in itself many times over is measured once") {
    helpers::expect_accepted(nested("struct", "struct { v: void }") + R"(
let held: S40 = undefined;
pub const f = fn(p: &mut S40, q: ^S40): usize {
    let s: S40 = undefined;
    let mut t: S40 = undefined;
    const c: S40 = undefined;
    _ = p; _ = q; _ = s; _ = &mut t; _ = &c; _ = &held;
    comptime @assert(@implements(S40, builtin.Copy));
    comptime @assert(@sizeOf(S40) == 0 and @alignOf(S40) == 1);
    return @sizeOf(S40);
};
)");
    helpers::expect_accepted(nested("union(enum)", "union(enum) { v: void, w: void }") + R"(
pub const f = fn(p: &S40): usize {
    _ = p;
    comptime @assert(@sizeOf(S1) > 0 and @sizeOf(S40) >= @sizeOf(S1));
    return @sizeOf(S40);
};
)");
}

TEST_CASE("What is at the bottom of a nested type is still found") {
    const auto run{helpers::analyze_accepted(nested("struct", "struct { mut v: [0]u32 }") + R"(
const align: usize = @alignOf(S40);
const copied: usize = if (@implements(S40, builtin.Copy)) 1 else 0;
)")};
    CHECK(run.int_value("align") == 4);
    CHECK(run.int_value("copied") == 0);
}

} // namespace ghoti::tests
