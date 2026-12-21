#pragma once

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/types/instance_id.hh"
#include "compiler/types/type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti::types {

// The width a character literal's untyped constant defaults to
constexpr u16 CHAR_CONSTANT_BITS{21};

// The widest integer type, `u65535`, which also bounds a packed aggregate's backing integer
constexpr u32 MAX_INT_BITS{65'535};

// `{bits, is_signed}` of a resolved `type_kind::INT`, or none for any other kind.
[[nodiscard]] auto as_integer(const type& t) noexcept -> stdx::option<types::integer>;
// Bit width of a resolved `type_kind::INT`; asserts the kind.
[[nodiscard]] auto int_width(const type& t) noexcept -> u16;
[[nodiscard]] auto is_signed_integer(const type& t) noexcept -> bool;
[[nodiscard]] auto is_unsigned_integer(const type& t) noexcept -> bool;
// `i32`, `u7`, or the C type's own name (`c_int`)
[[nodiscard]] auto int_display_name(const types::integer& info) -> std::string;
// Whether every value of `from` is also a value of `to`
[[nodiscard]] auto int_range_fits(const types::integer& from, const types::integer& to) noexcept
    -> bool;

// The instance id that tells `c_longdouble` apart from the `f64` / `f80` / `f128` it's sized as
inline constexpr instance_id C_LONGDOUBLE_INSTANCE{~u64{0}};
[[nodiscard]] auto           is_c_longdouble(const type& t) noexcept -> bool;

// Whether the compile-time integer `value` (two's-complement, up to 128 bits) is representable
// in the concrete integer type `target`
[[nodiscard]] auto comptime_int_fits(i128 value, const type& target, u32 ptr_bits) noexcept -> bool;
[[nodiscard]] auto
comptime_int_fits(const big_int& value, const type& target, u32 ptr_bits) noexcept -> bool;

// The format a compile-time float of type `t` is held in; `comptime_float` keeps full `f128`
[[nodiscard]] auto float_format_of(const type& t) noexcept -> stdx::option<float_format>;
// `value` rounded into `t`'s format, unchanged when `t` is not a float type
[[nodiscard]] auto fit_float(f128 value, const type& t) -> f128;

} // namespace ghoti::types
