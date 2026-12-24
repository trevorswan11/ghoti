#pragma once

#include <stdx/option.hh>

#include "types/type.hh"

namespace ghoti::types {

// True when `t` still contains an unbound generic parameter rather than a fully concrete type.
[[nodiscard]] auto is_generic_type(const type& t, bool unmodified = true) noexcept -> bool;

// A `type`-kinded slot that takes a type argument, as opposed to a still-deferred `[n]T`
[[nodiscard]] auto is_type_parameter_slot(const type& t) noexcept -> bool;

// True when a value of `t` holds a `type`, so it only exists at compile time and has no runtime
// representation
[[nodiscard]] auto holds_type_values(const type& t) noexcept -> bool;

// A value of `t` has no runtime form: it holds a `type`, or is an untyped number
[[nodiscard]] auto only_at_comptime(const type& t) noexcept -> bool;

// What `t` points at when it is a pointer or a reference
[[nodiscard]] auto pointee_of(const type& t) noexcept -> stdx::option<type&>;
// The interface a bound names: `I` for `I(Name = T)`, else the type itself
[[nodiscard]] auto bound_interface(type& t) noexcept -> type&;
// The interface a `!I` bound says a type must never implement, none for any other type
[[nodiscard]] auto negated_interface(type& t) noexcept -> stdx::option<type&>;

// Unwraps meta_type to obtain the denoted underlying instance type
template <typename Type> [[nodiscard]] auto denoted_type(Type& t) noexcept -> Type& {
    if (t.get_kind() == type_kind::TYPE) {
        if (const auto meta{t.get_data().template as_opt<types::meta_type>()}) {
            return meta->instance;
        }
    }
    return t;
}

} // namespace ghoti::types
