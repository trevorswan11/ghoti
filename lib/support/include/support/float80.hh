#pragma once

#include <compare>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti {

class binary80;
using f80 = binary80;

// An 80-bit x87 extended-precision value matching x87 instruction semantics.
// Unlike IEEE interchange formats, the leading integer bit is explicit, allowing
// encodings that hardware never produces: pseudo-denormals are interpreted as
// their encoded value, while unnormals, pseudo-infinities, and pseudo-NaNs are
// treated as invalid operands.
class binary80 {
  public:
    constexpr binary80() noexcept = default;

    // The value in the low 80 bits of `bits`
    [[nodiscard]] static auto from_bits(u128 bits) noexcept -> f80;
    [[nodiscard]] static auto from_f128(f128 value) -> f80;
    // Reads the `format` encoding in the low bits of `bits`, quieting a signaling NaN
    [[nodiscard]] static auto from_float(u128 bits, float_format format) -> f80;
    [[nodiscard]] static auto from_int(i128 value) -> f80;
    [[nodiscard]] static auto from_uint(u128 value) -> f80;
    [[nodiscard]] static auto infinity(bool negative = false) noexcept -> f80;
    // The negative quiet NaN an invalid operation gives
    [[nodiscard]] static auto indefinite() noexcept -> f80;
    [[nodiscard]] static auto zero(bool negative = false) noexcept -> f80;

    [[nodiscard]] auto bits() const noexcept -> u128 { return bits_; }
    [[nodiscard]] auto to_f128() const -> f128;
    // The `format` encoding of this value rounded to it
    [[nodiscard]] auto to_float(float_format format) const -> u128;
    // Truncates toward zero, none for a value the integer type can't hold
    [[nodiscard]] auto to_int() const -> stdx::option<i128>;
    [[nodiscard]] auto to_uint() const -> stdx::option<u128>;

    [[nodiscard]] auto floor() const -> f80;
    [[nodiscard]] auto ceil() const -> f80;
    [[nodiscard]] auto trunc() const -> f80;
    [[nodiscard]] auto sqrt() const -> f80;

    [[nodiscard]] auto is_nan() const noexcept -> bool;
    [[nodiscard]] auto is_signaling() const noexcept -> bool;
    // An unnormal, a pseudo-infinity or a pseudo-NaN
    [[nodiscard]] auto is_invalid() const noexcept -> bool;
    [[nodiscard]] auto is_infinite() const noexcept -> bool;
    [[nodiscard]] auto is_finite() const noexcept -> bool;
    [[nodiscard]] auto is_zero() const noexcept -> bool;
    [[nodiscard]] auto is_negative() const noexcept -> bool;

    // These change the sign alone, whatever the encoding
    [[nodiscard]] auto operator-() const noexcept -> f80;
    [[nodiscard]] auto abs() const noexcept -> f80;

    // A NaN or an invalid encoding is unordered, and `-0 == +0`
    [[nodiscard]] auto operator==(const f80& other) const -> bool;
    [[nodiscard]] auto operator<=>(const f80& other) const -> std::partial_ordering;

  private:
    [[nodiscard]] auto exponent() const noexcept -> u64;
    [[nodiscard]] auto significand() const noexcept -> u64 { return bits_.low; }

  private:
    u128 bits_{};
};

// Each computes the exact result and rounds it once, to nearest with ties to even
[[nodiscard]] auto operator+(f80 lhs, f80 rhs) -> f80;
[[nodiscard]] auto operator-(f80 lhs, f80 rhs) -> f80;
[[nodiscard]] auto operator*(f80 lhs, f80 rhs) -> f80;
[[nodiscard]] auto operator/(f80 lhs, f80 rhs) -> f80;
// C's `fmod`, which is always exact
[[nodiscard]] auto remainder_trunc(f80 lhs, f80 rhs) -> f80;

} // namespace ghoti
