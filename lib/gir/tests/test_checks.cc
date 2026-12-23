#include <algorithm>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <magic_enum/magic_enum.hpp>
#include <stdx/types.hh>
#include <utility>

#include "gir/checks.hh"
#include "gir/semantics.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti::tests {

namespace {

namespace checks    = gir::checks;
namespace semantics = gir::semantics;

// Whether `condition` holds for operands given as their exact values
[[nodiscard]] auto fails(checks::condition     condition,
                         semantics::int_op     op,
                         semantics::int_domain domain,
                         i64                   lhs,
                         i64                   rhs) -> bool {
    // NOLINTBEGIN(bugprone-signed-bitwise): the bounds of a signed domain are signed themselves
    const i64 min{domain.is_signed ? -(i64{1} << (domain.bits - 1)) : 0};
    const i64 max{domain.is_signed ? (i64{1} << (domain.bits - 1)) - 1
                                   : (i64{1} << domain.bits) - 1};
    // NOLINTEND(bugprone-signed-bitwise)
    switch (condition) {
    case checks::condition::OVERFLOWS: {
        const i64 exact{op == semantics::int_op::ADD   ? lhs + rhs
                        : op == semantics::int_op::SUB ? lhs - rhs
                                                       : lhs * rhs};
        return exact < min || exact > max;
    }
    case checks::condition::OPERAND_IS_MIN:   return lhs == min;
    case checks::condition::DIVISOR_IS_ZERO:  return rhs == 0;
    case checks::condition::MIN_BY_MINUS_ONE: return lhs == min && rhs == -1;
    case checks::condition::LEAVES_REMAINDER: return rhs != 0 && lhs % rhs != 0;
    case checks::condition::AMOUNT_TOO_WIDE:
        return rhs < 0 || std::cmp_greater_equal(rhs, domain.bits);
    case checks::condition::OUT_OF_BOUNDS: return false;
    }
    return false;
}

[[nodiscard]] auto value_of(u64 bits, semantics::int_domain domain) -> i64 {
    return domain.is_signed ? static_cast<i64>(semantics::signed_value(bits, domain))
                            : static_cast<i64>(bits);
}

} // namespace

TEST_CASE("An operation's checks fail exactly when folding it has no result") {
    const auto                  is_signed{GENERATE(true, false)};
    const semantics::int_domain domain{.bits = 5, .is_signed = is_signed};

    for (const auto op : magic_enum::enum_values<semantics::int_op>()) {
        const auto list{checks::checks_of(op, is_signed)};
        bool       agrees{true};
        for (u64 lhs{0}; lhs < 32; ++lhs) {
            for (u64 rhs{0}; rhs < 32; ++rhs) {
                // An operation that never panics may still have no compile-time result
                if (list.empty()) { continue; }
                const bool failed{std::ranges::any_of(list, [&](const checks::check& check) {
                    return fails(
                        check.fails_when, op, domain, value_of(lhs, domain), value_of(rhs, domain));
                })};
                agrees = agrees && failed == !semantics::fold_int(op, domain, lhs, rhs);
            }
        }
        INFO(magic_enum::enum_name(op));
        CHECK(agrees);
    }

    for (const auto op : magic_enum::enum_values<semantics::int_unary_op>()) {
        const auto list{checks::checks_of(op, is_signed)};
        bool       agrees{true};
        for (u64 value{0}; value < 32; ++value) {
            if (list.empty()) { continue; }
            const bool failed{fails(list.front().fails_when,
                                    semantics::int_op::SUB,
                                    domain,
                                    value_of(value, domain),
                                    0)};
            agrees = agrees && failed == !semantics::fold_int_unary(op, domain, value);
        }
        INFO(magic_enum::enum_name(op));
        CHECK(agrees);
    }
}

TEST_CASE("A float truncates into a type exactly when it is within its bounds") {
    const auto                  bits{GENERATE(u16{1}, u16{8}, u16{32}, u16{64})};
    const auto                  is_signed{GENERATE(true, false)};
    const semantics::int_domain domain{.bits = bits, .is_signed = is_signed};

    const auto bounds{checks::float_bounds_of(domain)};
    const auto below{f128::from_int(*bounds.below.to_i128())};
    const auto above{f128::from_int(*bounds.above.to_i128())};
    const auto step{f128::from_f64(0.25)};

    CHECK_FALSE(semantics::int_from_float(below, domain));
    CHECK(semantics::int_from_float(below + step, domain));
    CHECK(semantics::int_from_float(above - step, domain));
    CHECK_FALSE(semantics::int_from_float(above, domain));
}

} // namespace ghoti::tests
