#pragma once

#include <stdx/option.hh>

#include "types/type.hh"

namespace ghoti::types {

// A bare `fn(...)` value: the `{ctx, code}` pair rather than a thin code pointer
[[nodiscard]] auto is_erased_fn(const type& t) noexcept -> bool;

// `fn(...)` or `^fn(...)`: both lower to the same two-word `{ctx, code}` pair
[[nodiscard]] auto is_fat_callable(const type& t) noexcept -> bool;
// A pointer to memory holding a `fn(...)`, as a `[]fn(...)`'s `.ptr` is
[[nodiscard]] auto is_fn_slot_pointer(const type& t) noexcept -> bool;
// The erased function behind a `fn(...)` or `^fn(...)`
[[nodiscard]] auto fat_callable_fn(const type& t) noexcept -> stdx::option<const types::function&>;

// The signature behind a function value typed directly, by reference, or by pointer
[[nodiscard]] auto signature_of(const type& fn_value_type) noexcept
    -> stdx::option<const types::function&>;

} // namespace ghoti::types
