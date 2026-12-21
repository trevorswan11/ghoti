#include "compiler/sema/type/numbers.hh"

#include <string>
#include <utility>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/type.hh"
#include "compiler/syntax/token_type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti::sema {

auto int_display_name(const types::integer& info) -> std::string {
    if (info.c_type != types::c_int_type::NONE) {
        return std::string{syntax::token_type::C_TYPE_NAMES[std::to_underlying(info.c_type) - 1]};
    }
    return fmt::format("{}{}", info.is_signed ? 'i' : 'u', info.bits);
}

auto is_c_longdouble(const type& t) noexcept -> bool {
    return is_float(t.get_kind()) && t.get_instance_id() == C_LONGDOUBLE_INSTANCE;
}

auto as_integer(const type& t) noexcept -> stdx::option<types::integer> {
    if (t.get_kind() != type_kind::INT) { return stdx::none; }
    if (const auto info{t.get_data().as_opt<types::integer>()}) { return *info; }
    // Unresolved pooled twin: recover identity from the key's mirrored fields.
    return types::integer{t.get_key().get_int_bits(), t.get_key().get_int_signed()};
}

auto int_width(const type& t) noexcept -> u16 {
    const auto info{as_integer(t)};
    ASSERT(info, "int_width requires an INT type");
    return info->bits;
}

auto float_format_of(const type& t) noexcept -> stdx::option<float_format> {
    switch (t.get_kind()) {
    case type_kind::F16:            return float_format::HALF;
    case type_kind::F32:            return float_format::SINGLE;
    case type_kind::F64:            return float_format::DOUBLE;
    case type_kind::F80:            return float_format::X87;
    case type_kind::F128:
    case type_kind::COMPTIME_FLOAT: return float_format::QUAD;
    default:                        return stdx::none;
    }
}

auto fit_float(f128 value, const type& t) -> f128 {
    const auto format{float_format_of(t)};
    if (!format) { return value; }
    return value.round_to(*format);
}

auto comptime_int_fits(const big_int& value, const type& target, u32 ptr_bits) noexcept -> bool {
    switch (target.get_kind()) {
    case type_kind::INT: {
        const auto info{as_integer(target)};
        return !info || value.fits(info->bits, info->is_signed);
    }
    case type_kind::ISIZE: return value.fits(ptr_bits, true);
    case type_kind::USIZE: return value.fits(ptr_bits, false);
    default:               return true; // not a concrete integer target
    }
}

auto comptime_int_fits(i128 value, const type& target, u32 ptr_bits) noexcept -> bool {
    u16  bits{0};
    bool is_signed{false};
    switch (target.get_kind()) {
    case type_kind::INT: {
        const auto info{as_integer(target)};
        if (!info) { return true; }
        bits      = info->bits;
        is_signed = info->is_signed;
        break;
    }
    case type_kind::ISIZE:
        bits      = static_cast<u16>(ptr_bits);
        is_signed = true;
        break;
    case type_kind::USIZE: bits = static_cast<u16>(ptr_bits); break;
    default:               return true; // not a concrete integer target
    }
    // `u0` only holds 0
    if (bits == 0) { return value == 0; }
    if (bits >= 128) { return true; }

    if (is_signed) {
        const i128 max{(i128{1} << (bits - 1)) - 1};
        const i128 min{-(i128{1} << (bits - 1))};
        return value >= min && value <= max;
    }
    if (value < 0) { return false; }
    const u128 umax{bits >= 128 ? ~u128{0} : ((u128{1} << bits) - 1)};
    return static_cast<u128>(value) <= umax;
}

auto is_signed_integer(const type& t) noexcept -> bool {
    if (const auto info{as_integer(t)}) { return info->is_signed; }
    return t.get_kind() == type_kind::ISIZE;
}

auto is_unsigned_integer(const type& t) noexcept -> bool {
    if (const auto info{as_integer(t)}) { return !info->is_signed; }
    return t.get_kind() == type_kind::USIZE;
}

auto int_range_fits(const types::integer& from, const types::integer& to) noexcept -> bool {
    if (from.is_signed) { return to.is_signed && to.bits >= from.bits; }
    return to.is_signed ? to.bits > from.bits : to.bits >= from.bits;
}

} // namespace ghoti::sema
