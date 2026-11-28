#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/sema.hh"
#include "helpers/uir.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Complex label resolution") {
    helpers::expect_lowers("const a = l: do { let foo = 42; } while (blk: { break :blk false; });");
    helpers::expect_lowers(R"(
        let mut i: i32 = undefined;
        const a = outer: while (blk: { break :blk false; }) : (i += blk: {
            break :blk 42;
        }) {
            break :outer if (i == 42) 3 else blk: {
                let foo = 42;
                break :blk 42;
            };
        } else { let foo = 42; };
    )");
}

TEST_CASE("Unknown labels resolved") {
    const auto test_unknown_label = [](std::string_view name, usize col) -> void {
        helpers::expect_diagnostics(
            fmt::format("const f = fn(): void {{ for (0..2) |_| {{ {} :blk; }} }};", name),
            sema::diagnostic{
                fmt::format("Labeled {} statements must be used with a known label", name),
                sema::error::ILLEGAL_CONTROL_FLOW,
                std::pair{0UZ, col}});
    };

    test_unknown_label("break", 47);
    test_unknown_label("continue", 50);
}

TEST_CASE("A label can't share a name with the declaration it initializes") {
    const std::string_view body{GENERATE("let v = v: { break :v 3; };",
                                         "let v = (v: { break :v 3; });",
                                         "let v = 1 + (v: { break :nope 3; });")};
    CHECK(helpers::raised(fmt::format("const f = fn(): void {{ {} }};", body),
                          sema::error::SHADOWING_DECLARATION));
}

} // namespace ghoti::tests
