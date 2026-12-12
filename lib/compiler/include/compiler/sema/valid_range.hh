#pragma once

#include <stdx/types.hh>

namespace ghoti::sema {

// The values a scalar `bits` wide may hold: `start..=end`, wrapping past the top when `start > end`
struct valid_range {
    u128 start;
    u128 end;
    u16  bits;

    // Every bit of the scalar set
    [[nodiscard]] constexpr auto mask() const noexcept -> u128 {
        return bits >= 128 ? ~u128{0} : (u128{1} << bits) - 1;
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

} // namespace ghoti::sema
