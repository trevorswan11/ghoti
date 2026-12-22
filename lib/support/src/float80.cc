#include "support/float80.hh"

#include <compare>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/float128.hh"
#include "support/float_math.hh"
#include "support/int128.hh"

namespace ghoti {

namespace {

constexpr u64 EXPONENT_MASK{0x7fff};
constexpr u64 SIGN_BIT{0x8000};
constexpr u64 INTEGER_BIT{u64{1} << 63};
constexpr u64 QUIET_BIT{u64{1} << 62};

[[nodiscard]] auto make(u64 sign_and_exponent, u64 significand) noexcept -> f80 {
    return f80::from_bits((u128{sign_and_exponent} << 64) | u128{significand});
}

[[nodiscard]] auto quieted(f80 value) noexcept -> f80 {
    return f80::from_bits(value.bits() | u128{QUIET_BIT});
}

// What an operation on a NaN or an invalid encoding gives, none when it has neither
[[nodiscard]] auto nan_of(f80 operand) -> stdx::option<f80> {
    if (operand.is_invalid()) { return f80::indefinite(); }
    if (operand.is_nan()) { return quieted(operand); }
    return stdx::none;
}

[[nodiscard]] auto nan_of(f80 lhs, f80 rhs) -> stdx::option<f80> {
    if (lhs.is_invalid() || rhs.is_invalid()) { return f80::indefinite(); }
    if (!lhs.is_nan() || !rhs.is_nan()) { return lhs.is_nan() ? nan_of(lhs) : nan_of(rhs); }

    // A quiet NaN wins over a signaling one, then the larger significand, then the positive sign
    if (lhs.is_signaling() != rhs.is_signaling()) { return lhs.is_signaling() ? rhs : lhs; }
    if (lhs.bits().low != rhs.bits().low) {
        return quieted(lhs.bits().low > rhs.bits().low ? lhs : rhs);
    }
    return quieted(lhs.is_negative() ? rhs : lhs);
}

// A result whose operands were no NaNs, so a NaN here is an invalid operation's
[[nodiscard]] auto settled(f128 result) -> f80 {
    return result.is_nan() ? f80::indefinite() : f80::from_f128(result);
}

template <typename Operation>
[[nodiscard]] auto computed(f80 lhs, f80 rhs, Operation&& operation) -> f80 {
    if (const auto nan{nan_of(lhs, rhs)}) { return *nan; }
    return settled(operation(lhs.to_f128(), rhs.to_f128(), float_format::X87));
}

[[nodiscard]] auto computed(math_function function, f80 x) -> f80 {
    if (const auto nan{nan_of(x)}) { return *nan; }
    return settled(evaluate(function, x.to_f128(), float_format::X87));
}

} // namespace

auto f80::from_bits(u128 bits) noexcept -> f80 {
    f80 value;
    value.bits_ = bits & ((u128{1} << 80) - 1);
    return value;
}

auto f80::from_f128(f128 value) -> f80 {
    const auto encoded{from_bits(value.encode(float_format::X87))};
    return value.is_nan() ? quieted(encoded) : encoded;
}

auto f80::from_float(u128 bits, float_format format) -> f80 {
    if (format == float_format::X87) { return from_bits(bits); }
    return from_f128(f128::decode(bits, format));
}

auto f80::from_int(i128 value) -> f80 {
    return from_f128(f128::from_int(value, float_format::X87));
}

auto f80::from_uint(u128 value) -> f80 {
    return from_f128(f128::from_uint(value, float_format::X87));
}

auto f80::infinity(bool negative) noexcept -> f80 {
    return make(EXPONENT_MASK | (negative ? SIGN_BIT : 0), INTEGER_BIT);
}

auto f80::indefinite() noexcept -> f80 {
    return make(EXPONENT_MASK | SIGN_BIT, INTEGER_BIT | QUIET_BIT);
}

auto f80::zero(bool negative) noexcept -> f80 { return make(negative ? SIGN_BIT : 0, 0); }

auto f80::to_f128() const -> f128 {
    return f128::decode(nan_of(*this).value_or(*this).bits_, float_format::X87);
}

auto f80::to_float(float_format format) const -> u128 {
    return format == float_format::X87 ? bits_ : to_f128().encode(format);
}

auto f80::to_int() const -> stdx::option<i128> { return to_f128().to_int(); }

auto f80::to_uint() const -> stdx::option<u128> { return to_f128().to_uint(); }

auto f80::floor() const -> f80 { return computed(math_function::FLOOR, *this); }

auto f80::ceil() const -> f80 { return computed(math_function::CEIL, *this); }

auto f80::trunc() const -> f80 { return computed(math_function::TRUNC, *this); }

auto f80::sqrt() const -> f80 { return computed(math_function::SQRT, *this); }

auto f80::exponent() const noexcept -> u64 { return bits_.high & EXPONENT_MASK; }

auto f80::is_nan() const noexcept -> bool {
    return exponent() == EXPONENT_MASK && significand() > INTEGER_BIT;
}

auto f80::is_signaling() const noexcept -> bool {
    return is_nan() && (significand() & QUIET_BIT) == 0;
}

auto f80::is_invalid() const noexcept -> bool {
    return exponent() != 0 && (significand() & INTEGER_BIT) == 0;
}

auto f80::is_infinite() const noexcept -> bool {
    return exponent() == EXPONENT_MASK && significand() == INTEGER_BIT;
}

auto f80::is_finite() const noexcept -> bool {
    return exponent() != EXPONENT_MASK && !is_invalid();
}

auto f80::is_zero() const noexcept -> bool { return exponent() == 0 && significand() == 0; }

auto f80::is_negative() const noexcept -> bool { return (bits_.high & SIGN_BIT) != 0; }

auto f80::operator-() const noexcept -> f80 { return make(bits_.high ^ SIGN_BIT, bits_.low); }

auto f80::abs() const noexcept -> f80 { return make(bits_.high & EXPONENT_MASK, bits_.low); }

auto f80::operator==(const f80& other) const -> bool { return to_f128() == other.to_f128(); }

auto f80::operator<=>(const f80& other) const -> std::partial_ordering {
    return to_f128() <=> other.to_f128();
}

auto operator+(f80 lhs, f80 rhs) -> f80 { return computed(lhs, rhs, add); }

auto operator-(f80 lhs, f80 rhs) -> f80 { return computed(lhs, rhs, subtract); }

auto operator*(f80 lhs, f80 rhs) -> f80 { return computed(lhs, rhs, multiply); }

auto operator/(f80 lhs, f80 rhs) -> f80 { return computed(lhs, rhs, divide); }

auto remainder_trunc(f80 lhs, f80 rhs) -> f80 {
    return computed(lhs, rhs, [](f128 l, f128 r, float_format format) {
        return remainder_trunc(l, r, format);
    });
}

} // namespace ghoti
