#pragma once

#include <algorithm>
#include <bit>
#include <utility>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::types {

// A power-of-two number of bytes an address is a multiple of
enum class alignment : u64 {};

} // namespace ghoti::types

template <> struct stdx::nullable<ghoti::types::alignment> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::types::alignment {
        return ghoti::types::alignment{0};
    }
    [[nodiscard]] static constexpr auto is_valid(const ghoti::types::alignment& a) noexcept
        -> bool {
        return a != invalid();
    }
};

static_assert(sizeof(stdx::option<ghoti::types::alignment>) == sizeof(ghoti::types::alignment));

namespace ghoti::types {

[[nodiscard]] constexpr auto make_alignment(u64 bytes) noexcept -> alignment {
    ASSERT(std::has_single_bit(bytes), "An alignment is a power of two");
    return alignment{bytes};
}

[[nodiscard]] constexpr auto to_bytes(alignment a) noexcept -> u64 { return std::to_underlying(a); }

// Lets `fmt` print an alignment as its bytes
[[nodiscard]] constexpr auto format_as(alignment a) noexcept -> u64 { return to_bytes(a); }

// The bytes of an explicit alignment, or 0 for none, as `builtin`'s reflection spells it
[[nodiscard]] constexpr auto to_bytes_or_zero(stdx::option<alignment> a) noexcept -> u64 {
    return a ? to_bytes(*a) : 0;
}

// The stricter of two explicit alignments
[[nodiscard]] constexpr auto stricter(stdx::option<alignment> a, stdx::option<alignment> b) noexcept
    -> stdx::option<alignment> {
    if (!a) { return b; }
    if (!b) { return a; }
    return std::max(*a, *b);
}

} // namespace ghoti::types
