#pragma once

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/type.hh"

namespace ghoti::types {

// Whether `a` and `b` are one type apart from `mut` and `volatile`, at any depth
[[nodiscard]] auto is_same_unqualified(const type& a, const type& b) noexcept -> bool;
// Whether a `from` may stand where a signature says `to`, the same type that writes no more
[[nodiscard]] auto serves_as(const type& from, const type& to) noexcept -> bool;
// Whether a `from` converted to a `to`, the same but for `mut`, lets code write what it couldn't
[[nodiscard]] auto may_write_more(const type& from, const type& to) noexcept -> bool;
[[nodiscard]] auto is_assignable(const type& src, const type& dest) noexcept -> bool;

[[nodiscard]] auto is_implicit_widenable(const type& from, const type& to) noexcept -> bool;
// Whether `from` is an enum an `A || B` merge `to` was built from, at any depth
[[nodiscard]] auto is_enum_widenable(const type& from, const type& to) noexcept -> bool;

// Why an implicit `from` -> `to` conversion is rejected, naming user types through `names`
[[nodiscard]] auto cast_rejection_reason(const type&                        from,
                                         const type&                        to,
                                         u32                                ptr_bits,
                                         stdx::option<const type_name_map&> names = stdx::none)
    -> stdx::option<std::string>;

// Same params/return/variadic/conv, ignoring whether either side is an erased callable
[[nodiscard]] auto is_same_fn_signature(const type& a, const type& b) noexcept -> bool;
// A thin function flows into a `dyn Fn(...)` slot, never the reverse
[[nodiscard]] auto is_fn_assignable(const type& src, const type& dest) noexcept -> bool;

// `[N]T` and `@Vector(N, T)` in either order, which convert into each other by value
[[nodiscard]] auto is_array_vector_pair(const type& a, const type& b) noexcept -> bool;

// Whether `t` mentions `mut?` anywhere in its view or element types
[[nodiscard]] auto contains_poly(const type& t) noexcept -> bool;

} // namespace ghoti::types
