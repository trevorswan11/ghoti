#pragma once

#include <stdx/option.hh>

#include "types/type.hh"

namespace ghoti::types {

// A `dyn Fn(...)` value: the `{ctx, code}` pair rather than a `fn(...)`, which is code alone
[[nodiscard]] auto is_erased_fn(const type& t) noexcept -> bool;

// `dyn Fn(...)` or `^dyn Fn(...)`: both lower to the same two-word `{ctx, code}` pair
[[nodiscard]] auto is_fat_callable(const type& t) noexcept -> bool;
// `^fn(...)` or `^dyn Fn(...)`: a function that may be null, not the address of one held in memory
[[nodiscard]] auto is_nullable_fn(const type& t) noexcept -> bool;
// A pointer to memory holding a `fn(...)`, as a `[]fn(...)`'s `.ptr` is
[[nodiscard]] auto is_fn_slot_pointer(const type& t) noexcept -> bool;
// The erased function behind a `dyn Fn(...)` or `^dyn Fn(...)`
[[nodiscard]] auto fat_callable_fn(const type& t) noexcept -> stdx::option<const types::function&>;

// The signature behind a function value typed directly, by reference, or by pointer
[[nodiscard]] auto signature_of(const type& fn_value_type) noexcept
    -> stdx::option<const types::function&>;

} // namespace ghoti::types
