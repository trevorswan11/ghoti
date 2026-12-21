#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view RESULT_PRELUDE = R"(
const Result = builtin.Result;
const Option = builtin.Option;
)";

auto check_has_sema_error(std::string_view code, sema::error expected_error) -> void {
    CHECK(std::ranges::contains(helpers::resolver_error_codes(code), expected_error));
}

} // namespace

TEST_CASE("errdefer in infallible function is rejected") {
    check_has_sema_error("const f = fn(): i32 { errdefer {} return 0; };",
                         sema::error::ERRDEFER_IN_INFALLIBLE_FN);

    check_has_sema_error("const f = fn(): void { errdefer {} };",
                         sema::error::ERRDEFER_IN_INFALLIBLE_FN);
}

TEST_CASE("errdefer with mutable capture is rejected") {
    check_has_sema_error(std::string{RESULT_PRELUDE} + R"(
        const f = fn(): Result(i32, i32) {
            errdefer |&mut e| {}
            return .{ .ok = 1 };
        };
        )",
                         sema::error::ERRDEFER_MUTABLE_CAPTURE);

    check_has_sema_error(std::string{RESULT_PRELUDE} + R"(
        const f = fn(): Result(i32, i32) {
            errdefer |^mut e| {}
            return .{ .ok = 1 };
        };
        )",
                         sema::error::ERRDEFER_MUTABLE_CAPTURE);
}

TEST_CASE("errdefer body jump rejection") {
    check_has_sema_error(std::string{RESULT_PRELUDE} + R"(
        const f = fn(): Result(i32, i32) {
            errdefer { return; }
            return .{ .ok = 1 };
        };
        )",
                         sema::error::DEFER_BODY_JUMP);

    check_has_sema_error(std::string{RESULT_PRELUDE} + R"(
        const f = fn(): Result(i32, i32) {
            errdefer { break; }
            return .{ .ok = 1 };
        };
        )",
                         sema::error::DEFER_BODY_JUMP);

    check_has_sema_error(std::string{RESULT_PRELUDE} + R"(
        const f = fn(): Result(i32, i32) {
            errdefer { continue; }
            return .{ .ok = 1 };
        };
        )",
                         sema::error::DEFER_BODY_JUMP);
}

TEST_CASE("errdefer capture typing") {
    SECTION("by-value capture receives error payload type") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
            const f = fn(): Result(i32, bool) {
                errdefer |e| {
                    let check: bool = e;
                }
                return .{ .ok = 1 };
            };
        )");
    }

    SECTION("alias capture receives const reference / pointer type") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
            const f = fn(): Result(i32, bool) {
                errdefer |&e| {
                    let check: &bool = e;
                }
                errdefer |^p| {
                    let check_p: ^bool = p;
                }
                return .{ .ok = 1 };
            };
        )");
    }

    SECTION("discard capture is allowed") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
            const f = fn(): Result(i32, i32) {
                errdefer |_| {}
                return .{ .ok = 1 };
            };
        )");
    }

    SECTION("Option return type captures void") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
            const f = fn(): Option(i32) {
                errdefer |e| {
                    let v: void = e;
                }
                return .{ .some = 1 };
            };
        )");
    }
}

} // namespace ghoti::tests
