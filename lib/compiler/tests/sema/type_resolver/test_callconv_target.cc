#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The error codes analyzing `source` for `triple` reports
[[nodiscard]] auto codes_for(std::string_view source, std::string_view triple)
    -> std::vector<sema::error> {
    std::vector<sema::error> codes;
    for (const auto& d : helpers::analysis_diagnostics(source, {}, triple).errors) {
        codes.emplace_back(d.get_error());
    }
    return codes;
}

} // namespace

TEST_CASE("`.sysv` is rejected on a non-x86_64 target") {
    CHECK(codes_for("const f = fn() callconv(.sysv): void {};", "aarch64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.win64` is rejected on a non-x86_64 target") {
    CHECK(codes_for("const f = fn() callconv(.win64): void {};", "aarch64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.aapcs` is rejected on a non-arm target") {
    CHECK(codes_for("const f = fn() callconv(.aapcs): void {};", "x86_64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.sysv` is accepted on an x86_64 target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.sysv): void {};", {}, "x86_64-unknown-linux-gnu");
}

TEST_CASE("`.aapcs` is accepted on an arm target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.aapcs): void {};", {}, "armv7-unknown-linux-gnueabihf");
}

TEST_CASE("`.c` is accepted on any target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.c): void {};", {}, "aarch64-unknown-linux-gnu");
}

} // namespace ghoti::tests
