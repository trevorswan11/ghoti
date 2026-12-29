#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("Test shadowing") {
    helpers::expect_diagnostics(
        R"(const a = 2; test "foo" { let a = 3; })",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 30UZ}});
}

TEST_CASE("Illegal test location") {
    helpers::expect_diagnostics(
        "const a = fn(&self): void { test {} };",
        sema::diagnostic{sema::error::ILLEGAL_TEST_LOCATION, std::pair{0UZ, 28UZ}});
}

TEST_CASE("A test's subject must name something") {
    helpers::expect_diagnostics(
        "const free = fn(): void {}; test fre \"releases\" { }",
        sema::diagnostic{sema::error::UNDECLARED_IDENTIFIER, std::pair{0UZ, 33UZ}});
}

TEST_CASE("A test in an aggregate inside a function is rejected") {
    helpers::expect_diagnostics(
        "const Box = fn(comptime T: type): type { return struct { v: T, test { } }; };",
        sema::diagnostic{sema::error::ILLEGAL_TEST_LOCATION, std::pair{0UZ, 63UZ}});
}

TEST_CASE("Test-only builtins are rejected outside a test block") {
    helpers::expect_diagnostics(
        "const a = fn(): void { @expect(true); };",
        sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 23UZ}});
    helpers::expect_diagnostics(
        "const a = fn(): void { @require(true); };",
        sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 23UZ}});
    helpers::expect_diagnostics(
        "const a = fn(): void { @fail(); };",
        sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 23UZ}});
    helpers::expect_diagnostics(
        "const a = fn(): void { @skip(\"x\"); };",
        sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 23UZ}});
    helpers::expect_diagnostics(
        "@require(true);",
        sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 0UZ}});
    helpers::expect_diagnostics(
        "@fail();", sema::diagnostic{sema::error::TEST_BUILTIN_OUTSIDE_TEST, std::pair{0UZ, 0UZ}});
}

TEST_CASE("A `@[testing]` function may use the test builtins, but a closure inside it may not") {
    CHECK_FALSE(helpers::raised(R"(
        @[testing]
        const helper = fn(): void {
            @expect(true);
            @require(true);
            @skip();
        };
    )",
                                sema::error::TEST_BUILTIN_OUTSIDE_TEST));
    CHECK(helpers::raised(R"(
        @[testing]
        const helper = fn(): void {
            let inner = fn(): void { @require(true); };
            inner();
        };
    )",
                          sema::error::TEST_BUILTIN_OUTSIDE_TEST));
}

TEST_CASE("A `@[testing]` function is used only from a test or another one") {
    constexpr auto HELPER{R"(
        @[testing]
        const helper = fn(): void { @expect(true); };
    )"};
    const auto     raised{[&](std::string_view rest) {
        return helpers::raised(fmt::format("{}{}", HELPER, rest),
                               sema::error::TESTING_FN_OUTSIDE_TEST);
    }};
    CHECK_FALSE(raised(R"(test { helper(); })"));
    CHECK_FALSE(raised(R"(@[testing] const outer = fn(): void { helper(); };)"));
    CHECK(raised(R"(const plain = fn(): void { helper(); };)"));
    CHECK_FALSE(raised(R"(test { let f = helper; f(); })"));
    CHECK_FALSE(raised(R"(test { let c = fn(): void { helper(); }; c(); })"));
    CHECK(raised(R"(const plain = fn(): void { let c = fn(): void { helper(); }; c(); };)"));
}

} // namespace ghoti::tests
