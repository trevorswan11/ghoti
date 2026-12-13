#pragma once

#include <algorithm>
#include <array>
#include <compare>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/types.hh>

#include "support/int128.hh"

namespace ghoti {

// A big integer's limbs, held inline while they fit in 128 bits as nearly every value's do
class limb_list {
  public:
    limb_list() noexcept = default;
    limb_list(std::initializer_list<u64> limbs) { assign(limbs.begin(), limbs.size()); }
    limb_list(usize count, u64 limb) { assign(count, limb); }
    explicit limb_list(std::vector<u64> limbs) {
        if (limbs.size() <= few_.size()) {
            assign(limbs.data(), limbs.size());
            return;
        }
        size_ = limbs.size();
        many_ = std::move(limbs);
    }

    [[nodiscard]] auto size() const noexcept -> usize { return size_; }
    [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }
    [[nodiscard]] auto data(this auto&& self) noexcept {
        return self.size_ > self.few_.size() ? self.many_.data() : self.few_.data();
    }
    [[nodiscard]] auto operator[](this auto&& self, usize i) noexcept -> auto& {
        return self.data()[i];
    }
    [[nodiscard]] auto back(this auto&& self) noexcept -> auto& {
        return self.data()[self.size_ - 1];
    }
    [[nodiscard]] auto begin(this auto&& self) noexcept { return self.data(); }
    [[nodiscard]] auto end(this auto&& self) noexcept { return self.data() + self.size_; }
    [[nodiscard]] auto view() const noexcept -> gsl::span<const u64> { return {data(), size_}; }

    auto clear() noexcept -> void { size_ = 0; }
    auto emplace_back(u64 limb) -> void {
        resize(size_ + 1);
        back() = limb;
    }
    auto pop_back() noexcept -> void { resize(size_ - 1); }
    // New limbs are zero
    auto resize(usize count, u64 limb = 0) -> void;
    auto assign(usize count, u64 limb) -> void {
        clear();
        resize(count, limb);
    }

    [[nodiscard]] auto operator==(const limb_list& other) const noexcept -> bool {
        return std::ranges::equal(view(), other.view());
    }

  private:
    auto assign(const u64* limbs, usize count) -> void {
        clear();
        resize(count);
        std::copy_n(limbs, count, data());
    }

    std::array<u64, 2> few_{};
    std::vector<u64>   many_;
    usize              size_{0};
};

// An arbitrary-precision unsigned integer
class big_uint {
  public:
    big_uint() = default;
    explicit big_uint(u128 value);

    [[nodiscard]] static auto power(u32 base, u64 exponent) -> big_uint;

    // Little-endian 64-bit limbs, with no zero limb on top
    [[nodiscard]] static auto from_limbs(std::vector<u64> limbs) -> big_uint;
    [[nodiscard]] auto limbs() const noexcept -> gsl::span<const u64> { return limbs_.view(); }

    [[nodiscard]] auto is_zero() const noexcept -> bool { return limbs_.empty(); }
    [[nodiscard]] auto bit_length() const noexcept -> u64;
    [[nodiscard]] auto bit(u64 index) const noexcept -> bool;
    // Whether any of the lowest `count` bits is set
    [[nodiscard]] auto any_below(u64 count) const noexcept -> bool;
    [[nodiscard]] auto low_u128() const noexcept -> u128;

    auto shift_left(u64 count) -> void;
    auto shift_right(u64 count) -> void;
    // Keeps only the lowest `count` bits
    auto keep_low(u64 count) -> void;

    auto add(const big_uint& other) -> void;
    // Requires `*this >= other`
    auto subtract(const big_uint& other) -> void;
    auto multiply_add_small(u32 factor, u32 addend) -> void;
    // Divides in place, returning the remainder
    auto divide_small(u32 divisor) -> u32;

    friend auto operator*(const big_uint& lhs, const big_uint& rhs) -> big_uint;

    // Long division, returning the quotient and leaving the remainder in `numerator`
    [[nodiscard]] static auto divide(big_uint& numerator, const big_uint& divisor) -> big_uint;

    [[nodiscard]] auto to_decimal() const -> std::string;

    [[nodiscard]] auto operator<=>(const big_uint& other) const noexcept -> std::strong_ordering;
    [[nodiscard]] auto operator==(const big_uint& other) const noexcept -> bool = default;

  private:
    auto shift_left_one(bool low_bit) -> void;
    auto trim() -> void;

  private:
    limb_list limbs_;
};

} // namespace ghoti
