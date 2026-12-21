#pragma once

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::types {

// The values a scalar `bits` wide may hold: `start..=end`, wrapping past the top when `start > end`
struct valid_range {
    u128 start;
    u128 end;
    u16  bits;

    // Every bit of the scalar set
    [[nodiscard]] constexpr auto mask() const noexcept -> u128 {
        return bits >= 128 ? ~u128{0} : (u128{1} << bits) - 1;
    }
    // Whether `value` lies in the range
    [[nodiscard]] constexpr auto holds(u128 value) const noexcept -> bool {
        return ((value - start) & mask()) <= ((end - start) & mask());
    }
    // How many values lie outside the range
    [[nodiscard]] constexpr auto spare() const noexcept -> u128 {
        return (start - end - 1) & mask();
    }
    // The `i`th value outside the range, counting up from just past its end
    [[nodiscard]] constexpr auto spare_at(u128 i) const noexcept -> u128 {
        return (end + 1 + i) & mask();
    }
    // The range grown over its first `count` spare values
    [[nodiscard]] constexpr auto grown(u128 count) const noexcept -> valid_range {
        return valid_range{.start = start, .end = (end + count) & mask(), .bits = bits};
    }
};

// The smallest wrapping range of a `bits`-wide integer that holds every one of `values`
[[nodiscard]] auto covering_range(gsl::span<const big_int> values, u16 bits)
    -> stdx::option<valid_range>;

} // namespace ghoti::types
