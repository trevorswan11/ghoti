#include "gir/checks.hh"

#include <array>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <gsl/span>

#include "gir/semantics.hh"
#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::gir::checks {

namespace {

constexpr std::array SIGNED_ADD{check{condition::OVERFLOWS, "signed addition overflow"}};
constexpr std::array UNSIGNED_ADD{check{condition::OVERFLOWS, "unsigned addition overflow"}};
constexpr std::array SIGNED_SUB{check{condition::OVERFLOWS, "signed subtraction overflow"}};
constexpr std::array UNSIGNED_SUB{check{condition::OVERFLOWS, "unsigned subtraction overflow"}};
constexpr std::array SIGNED_MUL{check{condition::OVERFLOWS, "signed multiplication overflow"}};
constexpr std::array UNSIGNED_MUL{check{condition::OVERFLOWS, "unsigned multiplication overflow"}};
constexpr std::array SHIFT{check{condition::AMOUNT_TOO_WIDE, "shift amount out of range"}};
constexpr std::array NEGATION{check{condition::OPERAND_IS_MIN, "signed negation overflow"}};
constexpr std::array ABSOLUTE{check{condition::OPERAND_IS_MIN, "signed absolute value overflow"}};

constexpr check ZERO_DIVISOR{condition::DIVISOR_IS_ZERO, "integer division by zero"};
constexpr check DIVISION_OVERFLOW{condition::MIN_BY_MINUS_ONE, "signed division overflow"};
constexpr check REMAINDER{condition::LEAVES_REMAINDER, "exact division produced a remainder"};

constexpr std::array SIGNED_DIVISION{ZERO_DIVISOR, DIVISION_OVERFLOW};
constexpr std::array UNSIGNED_DIVISION{ZERO_DIVISOR};
constexpr std::array SIGNED_EXACT{ZERO_DIVISOR, DIVISION_OVERFLOW, REMAINDER};
constexpr std::array UNSIGNED_EXACT{ZERO_DIVISOR, REMAINDER};

} // namespace

auto checks_of(semantics::int_op op, bool is_signed) noexcept -> gsl::span<const check> {
    using enum semantics::int_op;
    switch (op) {
    case ADD:       return is_signed ? SIGNED_ADD : UNSIGNED_ADD;
    case SUB:       return is_signed ? SIGNED_SUB : UNSIGNED_SUB;
    case MUL:       return is_signed ? SIGNED_MUL : UNSIGNED_MUL;
    case DIV:
    case REM:
    case DIV_FLOOR:
    case MOD:
        if (is_signed) { return SIGNED_DIVISION; }
        return UNSIGNED_DIVISION;
    case DIV_EXACT:
        if (is_signed) { return SIGNED_EXACT; }
        return UNSIGNED_EXACT;
    case SHL:
    case SHR: return SHIFT;
    default:  return {};
    }
}

auto checks_of(semantics::int_unary_op op, bool is_signed) noexcept -> gsl::span<const check> {
    if (!is_signed) { return {}; }
    switch (op) {
    case semantics::int_unary_op::NEG: return NEGATION;
    case semantics::int_unary_op::ABS: return ABSOLUTE;
    default:                           return {};
    }
}

auto float_bounds_of(semantics::int_domain to) -> float_bounds {
    const big_int one{i128{1}};
    return {.below = big_int::min_of(to.bits, to.is_signed) - one,
            .above = big_int::max_of(to.bits, to.is_signed) + one};
}

auto excluded_value(std::string_view field) -> std::string {
    return fmt::format("value excluded by field '{}'", field);
}

auto inactive_field(std::string_view field) -> std::string {
    return fmt::format("accessed inactive union field '{}'", field);
}

} // namespace ghoti::gir::checks
