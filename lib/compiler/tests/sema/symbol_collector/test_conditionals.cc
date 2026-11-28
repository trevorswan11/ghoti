#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "helpers/uir.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto expected_diag(usize col) -> sema::diagnostic {
    return {"Attempt to shadow identifier 'a'; previous declaration here: 1:7",
            sema::error::SHADOWING_DECLARATION,
            std::pair{0UZ, col}};
}

} // namespace

TEST_CASE("If expression inner shadowing") {
    helpers::expect_diagnostics("const a = if (b) { let mut a: i32 = undefined; }; const b = true;",
                                expected_diag(27));
    helpers::expect_diagnostics(
        "const a = if (b) { let mut c: i32 = undefined; } else { let mut a: i32 = undefined; }; "
        "const b = true;",
        expected_diag(64));
}

TEST_CASE("Match shadowing assignee") {
    helpers::expect_diagnostics("const a = match (c) { b => |a| b, }; const b = 1; const c = 2;",
                                expected_diag(28));
    helpers::expect_diagnostics(
        "const a = match (c) { b => { let mut a: i32 = undefined; } }; const b = 1; const c = 2;",
        expected_diag(37));
    helpers::expect_diagnostics(
        "const a = match (b) { c => d, _ => { let mut a: i32 = undefined; } }; const b = 1; "
        "const c = 2; const d = 3;",
        expected_diag(45));
}

TEST_CASE("Match dispatch shadowing") {
    helpers::expect_diagnostics(
        "const a = match (e) { b => |c| { let mut c: i32 = undefined; } }; const b = 1; const e = "
        "2;",
        sema::diagnostic{"Attempt to shadow identifier 'c'; previous declaration here: 1:29",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 41UZ}});
}

namespace {

// The first error code analyzing `src` reports, if any
[[nodiscard]] auto first_collect_error(std::string_view src) -> stdx::option<sema::error> {
    const auto found{helpers::analysis_diagnostics(src)};
    if (found.errors.empty()) { return stdx::none; }
    return found.errors[0].get_error();
}

} // namespace

TEST_CASE("Control-flow constructs are rejected as bare top-level statements") {
    CHECK(first_collect_error("if (true) { let a = 1; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("if comptime (true) { let a = 1; } else { let b = 2; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("match (1) { _ => 0 };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("while (true) { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("for (0..3) |_| { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("loop { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("blk: { break :blk 1; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
}

TEST_CASE("Binding control flow with a top-level `const` is still allowed") {
    CHECK_FALSE(first_collect_error("const a = if (true) 1 else 2;"));
    CHECK_FALSE(first_collect_error("const a = if comptime (true) 1 else 2;"));
    CHECK_FALSE(first_collect_error("const a = match (1) { 1 => 10, _ => 20 };"));
    CHECK_FALSE(first_collect_error("const a = blk: { break :blk 7; };"));
    CHECK_FALSE(
        first_collect_error("const go = fn(): void {}; @export(go, .{ .name = \"main\" });"));
}

} // namespace ghoti::tests
