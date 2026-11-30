#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

// Diagnostics whose wording or acceptance the discovery pass found off (#583)
namespace ghoti::tests {

TEST_CASE("A store of the wrong type says what can't be assigned, without an IR term") {
    const auto diags{
        helpers::type_check_diags("pub const f = fn(): i32 { let a: i32 = 3.5; return a; };")};
    CHECK(diags.message_contains("Cannot assign 'comptime_float' to 'i32'"));
    CHECK_FALSE(diags.message_contains("in store"));
}

TEST_CASE("A mutable address of a named immutable binding isn't called a temporary") {
    for (const auto* const taken : {"&mut a", "^mut a"}) {
        const auto diags{helpers::type_check_diags(fmt::format(
            "pub const f = fn(): i32 {{ let a: i32 = 1; let r = {}; _ = r; return 0; }};", taken))};
        CHECK(diags.message_contains("immutable value"));
        CHECK_FALSE(diags.message_contains("temporary"));
    }
}

TEST_CASE("An exclusive range pattern with equal bounds suggests the inclusive one") {
    const auto diags{helpers::type_check_diags(
        "pub const f = fn(): i32 { let x: i32 = 3; return match (x) { 5..5 => 1, _ => 0 }; };")};
    CHECK(diags.message_contains("`5..=5`"));
}

TEST_CASE("A naked function holds only inline assembly") {
    CHECK(helpers::raised(R"(
        @[naked] const f = fn(): void { let x: i32 = 1; _ = x; };
        pub const main = fn(): i32 { f(); return 0; };
    )",
                          sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("A declaration exported as `main` beside a declared `main` is an error, as with "
          "`@export`") {
    CHECK(helpers::raised(R"(
        export("main") const a = fn(): i32 { return 0; };
        pub const main = fn(): i32 { return 1; };
    )",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
