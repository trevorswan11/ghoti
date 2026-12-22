#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A check is a branch to a call of its handler") {
    const auto name{GENERATE(values<std::string_view>({"expect", "require", "assert"}))};
    CAPTURE(name);
    auto ctx{helpers::checked_program(
        fmt::format("@[testing] const check = fn(ok: bool): void {{ @{}(ok, \"why\"); }};", name))};

    const auto check{helpers::dump_named_fn(*ctx, "check")};
    CHECK(check.contains(fmt::format("call @{}_handler(", name)));
    CHECK_FALSE(check.contains(fmt::format("@{}(", name)));
}

TEST_CASE("A failed @verify panics") {
    auto ctx{helpers::checked_program("const check = fn(ok: bool): void { @verify(ok); };")};

    const auto check{helpers::dump_named_fn(*ctx, "check")};
    CHECK(check.contains("call @panic_handler("));
    CHECK(check.contains("verification failed"));
    CHECK_FALSE(check.contains("@verify("));
}

TEST_CASE("A call of a `@[testing]` function returns early once it gave up on its test") {
    auto ctx{helpers::checked_program(R"(
        @[testing] const must = fn(ok: bool): i32 { @require(ok); return 7; };
        @[testing] const twice = fn(ok: bool): i32 { return must(ok) * 2; };
        const plain = fn(x: i32): i32 { return x; };
        @[testing] const unchecked = fn(x: i32): i32 { return plain(x); };
    )")};

    CHECK(helpers::dump_named_fn(*ctx, "twice").contains("__ghoti_test_aborted"));
    CHECK_FALSE(helpers::dump_named_fn(*ctx, "unchecked").contains("__ghoti_test_aborted"));
}

} // namespace ghoti::tests
