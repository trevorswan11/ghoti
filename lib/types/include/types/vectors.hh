#pragma once

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/type.hh"

namespace ghoti::types {

// The most lanes a `@Vector` may have: past this LLVM's code generation time grows quadratically,
// and at 65536 lanes it fails outright
constexpr u32 MAX_VECTOR_LEN{1U << 12U};

[[nodiscard]] auto vector_of(const type& t) noexcept -> stdx::option<const types::vector&>;
[[nodiscard]] auto is_vector(const type& t) noexcept -> bool;

// A vector's lane type, else `t` itself
template <typename Type> [[nodiscard]] auto lane_type_of(Type& t) noexcept -> Type& {
    if (const auto v{t.get_data().template as_opt<types::vector>()}) { return v->underlying; }
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter): types live in their context, never
    // in a temporary
    return t;
}

// A vector's width with its lanes back to back and no padding, `bool`s as single bits
[[nodiscard]] auto vector_bits(const types::vector& vec, u32 ptr_bits) noexcept -> u64;

// Why `lane` can't be a `@Vector` lane, or none when it can
[[nodiscard]] auto vector_lane_rejection(const type& lane) -> stdx::option<std::string>;

} // namespace ghoti::types
