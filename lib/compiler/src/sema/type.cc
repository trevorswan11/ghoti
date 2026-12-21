#include "compiler/sema/type.hh"

#include <algorithm>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/assert.hh>
#include <stdx/enum.hh>
#include <stdx/fixed/enum_map.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/module.hh"
#include "compiler/syntax/token_type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/float_math.hh"
#include "support/int128.hh"
#include "support/string_utils.hh"

namespace ghoti::sema {

namespace {

using type_mapping = std::pair<type_kind, std::string_view>;

// The qualifier a `^`/`&`/`[]` container spells before its element
auto container_qualifier(const type& container) -> std::string_view {
    if (container.is_poly()) { return "mut? "; }
    if (container.is_volatile()) { return container.is_constant() ? "volatile " : "mut volatile "; }
    return container.is_constant() ? "" : "mut ";
}

// A bare `volatile T` / `mut volatile T` type carries its qualifier on its own key
auto leaf_qualifier(const type& leaf) -> std::string_view {
    if (!leaf.is_volatile()) { return ""; }
    return leaf.is_constant() ? "volatile " : "mut volatile ";
}

// `[N]&T` / `[]&T` decays element-wise to `[N]^T` / `[]^T`: same referent, no mutability gain.
[[nodiscard]] auto ref_elem_decays_to_ptr(const type& src_elem, const type& dest_elem) noexcept
    -> bool {
    const auto r{src_elem.get_data().as_opt<types::reference>()};
    const auto p{dest_elem.get_data().as_opt<types::pointer>()};
    if (!r || !p) { return false; }
    if (r->underlying.is_constant() && !p->underlying.is_constant()) { return false; }
    return is_same_unqualified(r->underlying, p->underlying);
}

// Copying an array copies its element values, so the element's own qualifier is irrelevant and
// nested arrays recurse as values
[[nodiscard]] auto is_elem_value_copyable(const type& src_elem, const type& dest_elem) noexcept
    -> bool {
    if (src_elem == dest_elem) { return true; }

    const auto src_kind{src_elem.get_kind()};
    const auto dest_kind{dest_elem.get_kind()};
    const auto is_view{[](type_kind kind) {
        return kind == type_kind::POINTER || kind == type_kind::REFERENCE ||
               kind == type_kind::SLICE;
    }};

    if (is_view(src_kind) || is_view(dest_kind)) {
        if (src_elem.is_constant() && !dest_elem.is_constant()) { return false; }
        if (ref_elem_decays_to_ptr(src_elem, dest_elem)) { return true; }
        if (src_kind != dest_kind) { return false; }
        const auto view_parts{[](const type& t) -> std::pair<stdx::option<const type&>, bool> {
            const auto& data{t.get_data()};
            if (const auto p{data.as_opt<types::pointer>()}) { return {p->underlying, false}; }
            if (const auto r{data.as_opt<types::reference>()}) { return {r->underlying, false}; }
            if (const auto sl{data.as_opt<types::slice>()}) {
                return {sl->underlying, sl->null_terminated};
            }
            return {stdx::none, false};
        }};
        const auto [src_pointee, src_nt]{view_parts(src_elem)};
        const auto [dest_pointee, dest_nt]{view_parts(dest_elem)};
        if (!src_pointee || !dest_pointee || src_nt != dest_nt) { return false; }
        if (src_pointee->is_constant() && !dest_pointee->is_constant()) { return false; }
        return is_same_unqualified(*src_pointee, *dest_pointee);
    }

    if (const auto a_src{src_elem.get_data().as_opt<types::array>()}) {
        const auto a_dest{dest_elem.get_data().as_opt<types::array>()};
        return a_dest && a_src->len == a_dest->len &&
               a_src->null_terminated == a_dest->null_terminated &&
               is_elem_value_copyable(a_src->underlying, a_dest->underlying);
    }
    return is_same_unqualified(src_elem, dest_elem);
}

[[nodiscard]] constexpr auto float_significand_bits(type_kind kind) noexcept -> u16 {
    switch (kind) {
    case type_kind::F16:  return 11;
    case type_kind::F32:  return 24;
    case type_kind::F64:  return 53;
    case type_kind::F80:  return 64;
    case type_kind::F128: return 113;
    default:              return 0;
    }
}

constexpr auto TYPE_KIND_NAMES{[] {
    stdx::fixed::enum_map<type_kind, string_utils::fixed_str<32>> map{};
    for (const auto kind : stdx::enum_range<type_kind>()) {
        map[kind] = string_utils::lowercase_str<32>(magic_enum::enum_name(kind));
    }
    map[type_kind::VOID_]        = string_utils::fixed_str<32>{"void"};
    map[type_kind::ENUM_LITERAL] = string_utils::fixed_str<32>{"@EnumLiteral()"};
    return map;
}()};

[[nodiscard]] auto same_signature(const types::function& a,
                                  const types::function& b,
                                  bool                   with_conv) noexcept -> bool {
    if ((with_conv && a.conv != b.conv) || a.is_variadic != b.is_variadic ||
        a.params.size() != b.params.size()) {
        return false;
    }
    for (const auto& [param_a, param_b] : std::views::zip(a.params, b.params)) {
        if (!is_same_unqualified(*param_a, *param_b)) { return false; }
    }
    return is_same_unqualified(a.return_type, b.return_type);
}

} // namespace

auto type_kind_display_name(type_kind kind) noexcept -> std::string_view {
    return TYPE_KIND_NAMES[kind];
}

auto int_display_name(const types::integer& info) -> std::string {
    if (info.c_type != types::c_int_type::NONE) {
        return std::string{syntax::token_type::C_TYPE_NAMES[std::to_underlying(info.c_type) - 1]};
    }
    return fmt::format("{}{}", info.is_signed ? 'i' : 'u', info.bits);
}

auto is_c_longdouble(const type& t) noexcept -> bool {
    return is_float(t.get_kind()) && t.get_instance_id() == C_LONGDOUBLE_INSTANCE;
}

auto type_kind_display_name(const type& t) -> std::string {
    if (const auto info{as_integer(t)}) { return int_display_name(*info); }
    if (t.get_kind() == type_kind::ENUM_LITERAL) { return "@EnumLiteral()"; }
    if (is_c_longdouble(t)) { return std::string{syntax::token_type::C_LONGDOUBLE_NAME}; }
    return std::string{type_kind_display_name(t.get_kind())};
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

auto packed_field_bits(const type& t, u32 ptr_bits) noexcept -> stdx::option<u32> {
    switch (t.get_kind()) {
    case type_kind::INT:       return int_width(t);
    case type_kind::BOOL:      return 1U;
    case type_kind::ISIZE:
    case type_kind::USIZE:     return ptr_bits;
    case type_kind::POINTER:
    case type_kind::REFERENCE: {
        // A `&dyn I` / `^dyn I` fat pointer is two words, so like a slice it has no packed form
        const auto referent{pointee_of(t)};
        if (referent && referent->get_kind() == type_kind::DYN) { return stdx::none; }
        return ptr_bits;
    }
    case type_kind::F16:
    case type_kind::F32:
    case type_kind::F64:
    case type_kind::F80:
    case type_kind::F128: return float_bits(t.get_kind());
    case type_kind::ENUM:
        if (const auto e{t.get_data().as_opt<types::enum_t>()}) {
            return packed_field_bits(e->underlying, ptr_bits);
        }
        return stdx::none;
    case type_kind::STRUCT:
        if (const auto st{t.get_data().as_opt<types::struct_t>()}; st && st->is_bit_packed()) {
            return packed_backing_bits(*st, ptr_bits);
        }
        return stdx::none;
    case type_kind::UNION:
        if (const auto ut{t.get_data().as_opt<types::union_t>()}; ut && ut->is_bit_packed()) {
            return packed_union_backing_bits(*ut, ptr_bits);
        }
        return stdx::none;
    case type_kind::ARRAY:
        if (const auto arr{t.get_data().as_opt<types::array>()}) {
            if (const auto elem{packed_field_bits(arr->underlying, ptr_bits)}) {
                const u64 total{static_cast<u64>(*elem) * arr->len};
                if (total <= MAX_INT_BITS) { return static_cast<u32>(total); }
            }
        }
        return stdx::none;
    default: return stdx::none;
    }
}

auto packed_backing_bits(const types::struct_t& s, u32 ptr_bits) noexcept -> stdx::option<u32> {
    u64 total{0};
    for (const auto field : s.fields) {
        if (!field) { continue; }
        const auto bits{packed_field_bits(*field, ptr_bits)};
        if (!bits) { return stdx::none; }
        total += *bits;
    }
    if (total < 1 || total > MAX_INT_BITS) { return stdx::none; }
    return static_cast<u32>(total);
}

auto packed_field_offset(const types::struct_t& s, usize idx, u32 ptr_bits) noexcept -> u32 {
    u64 offset{0};
    for (usize i{0}; i < idx && i < s.fields.size(); ++i) {
        if (s.fields[i]) { offset += packed_field_bits(*s.fields[i], ptr_bits).value_or(0); }
    }
    return static_cast<u32>(offset);
}

auto packed_union_backing_bits(const types::union_t& u, u32 ptr_bits) noexcept
    -> stdx::option<u32> {
    u64 widest{0};
    for (const auto field : u.fields) {
        if (!field) { continue; }
        const auto bits{packed_field_bits(*field, ptr_bits)};
        if (!bits) { return stdx::none; }
        widest = std::max<u64>(widest, *bits);
    }
    if (widest < 1 || widest > MAX_INT_BITS) { return stdx::none; }
    return static_cast<u32>(widest);
}

auto is_flattened_field(const type& aggregate, usize idx) noexcept -> bool {
    if (const auto st{aggregate.get_data().as_opt<types::struct_t>()}) {
        return st->is_field_flattened(idx);
    }
    const auto ut{aggregate.get_data().as_opt<types::union_t>()};
    return ut && ut->is_field_flattened(idx);
}

auto find_aggregate_field(type& denoted, std::string_view name) noexcept
    -> stdx::option<field_lookup_result> {
    if (const auto st{denoted.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->field_names.size(); ++i) {
            if (st->field_names[i] == name) { return field_lookup_result{i, *st->fields[i]}; }
        }
    }
    if (const auto ut{denoted.get_data().as_opt<types::union_t>()}) {
        for (usize i{0}; i < ut->field_names.size(); ++i) {
            if (ut->field_names[i] == name) { return field_lookup_result{i, *ut->fields[i]}; }
        }
    }
    return stdx::none;
}

auto is_signed_integer(const type& t) noexcept -> bool {
    if (const auto info{as_integer(t)}) { return info->is_signed; }
    return t.get_kind() == type_kind::ISIZE;
}

auto is_unsigned_integer(const type& t) noexcept -> bool {
    if (const auto info{as_integer(t)}) { return !info->is_signed; }
    return t.get_kind() == type_kind::USIZE;
}

// Whether every value of `from` is also a value of `to`
auto int_range_fits(const types::integer& from, const types::integer& to) noexcept -> bool {
    if (from.is_signed) { return to.is_signed && to.bits >= from.bits; }
    return to.is_signed ? to.bits > from.bits : to.bits >= from.bits;
}

namespace {

[[nodiscard]] auto same_enum(const type& a, const type& b) noexcept -> bool {
    return a.get_kind() == type_kind::ENUM && b.get_kind() == type_kind::ENUM &&
           a.has_symbol_table_idx() && b.has_symbol_table_idx() &&
           a.get_symbol_table_idx() == b.get_symbol_table_idx();
}

[[nodiscard]] auto merged_sources(const type& t) noexcept -> gsl::span<const gsl::not_null<type*>> {
    const auto en{t.get_data().as_opt<types::enum_t>()};
    return en ? en->merged_from : gsl::span<const gsl::not_null<type*>>{};
}

// Whether `leaf` is `merged` or one of the enums it was built from, at any depth
[[nodiscard]] auto merge_contains(const type& merged, const type& leaf) noexcept -> bool {
    if (same_enum(merged, leaf)) { return true; }
    return std::ranges::any_of(merged_sources(merged), [&leaf](const auto source) {
        return merge_contains(*source, leaf);
    });
}

// Whether every enum `from` was built from, or `from` itself, is part of `to`
[[nodiscard]] auto merge_covers(const type& to, const type& from) noexcept -> bool {
    const auto sources{merged_sources(from)};
    if (sources.empty()) { return merge_contains(to, from); }
    return std::ranges::all_of(sources,
                               [&to](const auto source) { return merge_covers(to, *source); });
}

} // namespace

auto is_enum_widenable(const type& from, const type& to) noexcept -> bool {
    if (from.get_kind() != type_kind::ENUM || to.get_kind() != type_kind::ENUM) { return false; }
    if (same_enum(from, to) || merged_sources(to).empty()) { return false; }
    return merge_covers(to, from);
}

auto is_implicit_widenable(const type& from, const type& to) noexcept -> bool {
    const auto from_kind{from.get_kind()};
    const auto to_kind{to.get_kind()};
    if (is_enum_widenable(from, to)) { return true; }

    // An unsuffixed integer literal coerces to any concrete integer or float
    if (from_kind == type_kind::COMPTIME_INT) { return is_numeric(to_kind); }
    if (from_kind == type_kind::COMPTIME_FLOAT) {
        return is_float(to_kind) || to_kind == type_kind::COMPTIME_FLOAT;
    }
    // A concrete numeric also flows into a `comptime_*` slot
    if (to_kind == type_kind::COMPTIME_INT) { return is_integer(from_kind); }
    if (to_kind == type_kind::COMPTIME_FLOAT) {
        return is_float(from_kind) || is_integer(from_kind);
    }

    // A float widens to any wider float (`f16 -> f32 -> f64 -> f80 -> f128`).
    if (is_float(from_kind)) {
        if (!is_float(to_kind)) { return false; }
        // `c_longdouble` and the float it's sized as hold the same values
        if (is_c_longdouble(from) != is_c_longdouble(to)) {
            return float_bits(from_kind) <= float_bits(to_kind);
        }
        return float_bits(from_kind) < float_bits(to_kind);
    }

    const auto from_int{as_integer(from)};
    if (!from_int) { return false; }

    // A fixed-width integer widens to a float only when the float's significand can represent
    // every value in the integer's range exactly
    if (is_float(to_kind)) {
        const auto sig_bits{float_significand_bits(to_kind)};
        return from_int->is_signed ? from_int->bits <= sig_bits + 1 : from_int->bits <= sig_bits;
    }

    // Narrow integers widen into the same-signedness pointer-sized type, mirroring the
    // pre-unification pair table (`i8..i32 -> isize`, `u8..u32 -> usize`).
    if (to_kind == type_kind::ISIZE) { return from_int->is_signed && from_int->bits < 64; }
    if (to_kind == type_kind::USIZE) { return !from_int->is_signed && from_int->bits < 64; }

    const auto to_int{as_integer(to)};
    if (!to_int) { return false; }
    if (from_int->c_type != types::c_int_type::NONE || to_int->c_type != types::c_int_type::NONE) {
        return int_range_fits(*from_int, *to_int);
    }
    if (to_int->bits <= from_int->bits) { return false; }
    if (from_int->is_signed) { return to_int->is_signed; }
    return true; // uW widens to any wider iV or uV
}

auto cast_rejection_reason(const type&                        from,
                           const type&                        to,
                           u32                                ptr_bits,
                           stdx::option<const type_name_map&> names) -> stdx::option<std::string> {
    if (is_same_unqualified(from, to) || is_implicit_widenable(from, to)) { return stdx::none; }

    // The same signature called another way, which only a trampoline into an erased `fn` bridges
    const auto f_from{from.get_data().as_opt<types::function>()};
    const auto f_to{to.get_data().as_opt<types::function>()};
    if (f_from && f_to && !f_from->erased && !f_to->erased && f_from->conv != f_to->conv &&
        same_signature(*f_from, *f_to, false)) {
        return fmt::format(
            "it uses calling convention '.{}', not '.{}'{}",
            ast::calling_convention_name(f_from->conv),
            ast::calling_convention_name(f_to->conv),
            f_from->conv == ast::calling_convention::AUTO
                ? fmt::format("; declare the function with `callconv(.{})` to hand it to C",
                              ast::calling_convention_name(f_to->conv))
                : std::string{});
    }

    const auto from_kind{from.get_kind()};
    const auto to_kind{to.get_kind()};

    // Integer -> Integer
    if (is_integer(from_kind) && is_integer(to_kind)) {
        const auto effective_bits = [](const type& t, u32 p_bits) noexcept -> u32 {
            switch (t.get_kind()) {
            case type_kind::INT:   return int_width(t);
            case type_kind::ISIZE:
            case type_kind::USIZE: return p_bits;
            default:               return 0;
            }
        };

        const auto from_bits{effective_bits(from, ptr_bits)};
        const auto to_bits{effective_bits(to, ptr_bits)};
        const bool from_signed{is_signed_integer(from)};
        const bool to_signed{is_signed_integer(to)};

        if (from_bits > to_bits && from_signed == to_signed) {
            return fmt::format(
                "narrowing conversion from '{}' to '{}' may truncate high bits; use @intCast for a "
                "checked conversion or @truncate to discard high bits",
                from.to_string(names),
                to.to_string(names));
        }
        if (from_bits == to_bits && from_signed != to_signed) {
            return fmt::format(
                "conversion from '{}' to '{}' changes signedness and may change the represented "
                "value; use @intCast for a checked conversion or @bitCast to reinterpret the bits",
                from.to_string(names),
                to.to_string(names));
        }
        if (from_bits > to_bits && from_signed != to_signed) {
            return fmt::format(
                "conversion from '{}' to '{}' narrows width and changes signedness; use @intCast "
                "for a checked conversion or @truncate to discard high bits",
                from.to_string(names),
                to.to_string(names));
        }
        if (from_bits < to_bits && from_signed && !to_signed) {
            return fmt::format(
                "conversion from signed '{}' to unsigned '{}' cannot represent negative values; "
                "use @intCast for a checked conversion",
                from.to_string(names),
                to.to_string(names));
        }
        return stdx::none;
    }

    // Float -> Float
    if (is_float(from_kind) && is_float(to_kind)) {
        if (float_bits(from_kind) > float_bits(to_kind)) {
            return fmt::format(
                "narrowing conversion from '{}' to '{}' may lose precision; use @floatCast for "
                "an explicit conversion",
                from.to_string(names),
                to.to_string(names));
        }
        return stdx::none;
    }

    // Enum <-> Integer
    if (from_kind == type_kind::ENUM && is_integer(to_kind)) {
        return fmt::format("conversion from enum '{}' to integer '{}' requires an explicit cast; "
                           "use @backingInt for an explicit conversion",
                           from.to_string(names),
                           to.to_string(names));
    }
    if (is_integer(from_kind) && to_kind == type_kind::ENUM) {
        return fmt::format("conversion from integer '{}' to enum '{}' requires an explicit cast; "
                           "use @fromBackingInt for an explicit conversion",
                           from.to_string(names),
                           to.to_string(names));
    }

    // Float <-> Integer
    if (is_float(from_kind) && is_integer(to_kind)) {
        return fmt::format(
            "conversion from '{}' to '{}' truncates fractional part; use @intFromFloat for an "
            "explicit conversion",
            from.to_string(names),
            to.to_string(names));
    }
    if (is_integer(from_kind) && is_float(to_kind)) {
        return fmt::format(
            "conversion from '{}' to '{}' may lose precision; use @floatFromInt for an explicit "
            "conversion",
            from.to_string(names),
            to.to_string(names));
    }

    // Bool <-> Integer / Pointer
    if ((is_integer(from_kind) || from_kind == type_kind::POINTER) && to_kind == type_kind::BOOL) {
        return fmt::format(
            "conversion from '{}' to 'bool' tests non-zero; use @boolFromInt for an explicit "
            "conversion",
            from.to_string(names));
    }
    if (from_kind == type_kind::BOOL && is_integer(to_kind)) {
        return fmt::format(
            "conversion from 'bool' to '{}' maps false/true to 0/1; use @intFromBool for an "
            "explicit conversion",
            to.to_string(names));
    }

    return stdx::none;
}

auto type_name_map::identity_of(const type& t) -> stdx::option<identity> {
    const auto table{t.get_symbol_table_idx_opt()};
    if (!table) { return stdx::none; }
    const auto instance{t.get_instance_id()};
    return identity{.table = *table, .instance = instance ? static_cast<u64>(*instance) : ~u64{0}};
}

auto type_name_map::identity_hash::operator()(const identity& id) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(id.table)};
    h.combine(id.instance);
    return h.finalize();
}

auto type_name_map::insert_or_assign(const type& t, std::string_view name) -> void {
    if (const auto id{identity_of(t)}) {
        by_identity_.insert_or_assign(*id, name);
        return;
    }
    by_type_.insert_or_assign(&t, name);
}

auto type_name_map::find(const type& t) const -> stdx::option<std::string_view> {
    if (const auto id{identity_of(t)}) {
        if (const auto it{by_identity_.find(*id)}; it != by_identity_.end()) { return it->second; }
    } else if (const auto it{by_type_.find(&t)}; it != by_type_.end()) {
        return it->second;
    }
    if (parent_) { return parent_->find(t); }
    return stdx::none;
}

auto type::to_string(stdx::option<const type_name_map&> names) const -> std::string {
    if (names) {
        // A `volatile` copy says so, as a scalar's does; `mut` shows on the container holding it
        if (const auto name{names->find(*this)}) {
            return fmt::format("{}{}", leaf_qualifier(*this), *name);
        }
    }

    if (is_c_longdouble(*this)) {
        return fmt::format("{}{}", leaf_qualifier(*this), syntax::token_type::C_LONGDOUBLE_NAME);
    }
    // An INT's width lives on the key, so it stringifies even before the payload is resolved.
    if (get_kind() == type_kind::INT) {
        const auto info{as_integer(*this)};
        return fmt::format("{}{}", leaf_qualifier(*this), int_display_name(*info));
    }
    return data_.visit(
        [this, names](types::pointer ptr) {
            return fmt::format("^{}{}{}",
                               ptr.alignment ? fmt::format("align({}) ", *ptr.alignment) : "",
                               container_qualifier(*this),
                               ptr.underlying.to_string(names));
        },
        [this, names](types::reference ref) {
            return fmt::format(
                "&{}{}", container_qualifier(*this), ref.underlying.to_string(names));
        },
        [this, names](types::slice slice) {
            return fmt::format("[{}]{}{}{}",
                               slice.null_terminated ? ":0" : "",
                               slice.alignment ? fmt::format("align({}) ", *slice.alignment) : "",
                               container_qualifier(*this),
                               slice.underlying.to_string(names));
        },
        [this, names](types::array arr) {
            return fmt::format("[{}{}]{}{}",
                               arr.len,
                               arr.null_terminated ? ":0" : "",
                               container_qualifier(*this),
                               arr.underlying.to_string(names));
        },
        [names](types::vector vec) {
            return fmt::format("@Vector({}, {})", vec.len, vec.underlying.to_string(names));
        },
        [this, names](const types::deferred_array& arr) {
            std::string dim;
            if (arr.array.dimension) {
                if (const auto lit{arr.enclosing.ast.get_as_opt<ast::int_literal_expr>(
                        *arr.array.dimension)}) {
                    dim = fmt::to_string(lit->value);
                } else if (const auto id{arr.enclosing.ast.get_as_opt<ast::identifier_expr>(
                               *arr.array.dimension)}) {
                    dim = std::string{id->name};
                } else {
                    dim = "_";
                }
            }
            return fmt::format("[{}{}]{}{}",
                               dim,
                               arr.array.null_terminated ? ":0" : "",
                               container_qualifier(*this),
                               arr.underlying.to_string(names));
        },
        [names](types::function fn) {
            auto params_str{fmt::to_string(
                fmt::join(fn.params | std::views::transform([names](gsl::not_null<type*> param) {
                              return param->to_string(names);
                          }),
                          ", "))};
            if (fn.is_variadic) { params_str += params_str.empty() ? "..." : ", ..."; }
            // A thin pointer to code of another convention is written `extern fn`
            const bool foreign{!fn.erased && fn.conv != ast::calling_convention::AUTO};
            const auto conv{
                foreign && fn.conv != ast::calling_convention::C
                    ? fmt::format(" callconv(.{})", ast::calling_convention_name(fn.conv))
                    : std::string{}};
            return fmt::format("{}fn({}){}: {}",
                               foreign ? "extern " : "",
                               params_str,
                               conv,
                               fn.return_type.to_string(names));
        },
        [names](types::closure_t c) {
            return fmt::format("closure {}", c.signature.to_string(names));
        },
        [](types::module_t mod) {
            return fmt::format("module {}", mod.imported.path.stem().string());
        },
        [names](types::enum_t e) {
            return fmt::format("enum : {}", e.underlying.to_string(names));
        },
        [names](types::dyn_t d) {
            const auto&              iface{d.interface.get_data().as<types::interface_t>()};
            std::vector<std::string> bound;
            for (usize i{0}; i < d.assoc_bindings.size(); ++i) {
                if (!d.assoc_bindings[i]) { continue; }
                bound.emplace_back(fmt::format(
                    "{} = {}", iface.assoc_type_names[i], d.assoc_bindings[i]->to_string(names)));
            }
            const auto iface_name{d.interface.to_string(names)};
            if (bound.empty()) { return fmt::format("dyn {}", iface_name); }
            return fmt::format("dyn {}({})", iface_name, fmt::join(bound, ", "));
        },
        [](types::frame_t f) { return fmt::format("@Frame({})", f.name); },
        [names](types::bound_t b) {
            std::vector<std::string> bound;
            for (usize i{0}; i < b.names.size(); ++i) {
                bound.emplace_back(
                    fmt::format("{} = {}", b.names[i], b.types[i]->to_string(names)));
            }
            return fmt::format("{}({})", b.interface.to_string(names), fmt::join(bound, ", "));
        },
        [this, names](const types::struct_t& st) {
            // An anonymous struct has no spelling, so it reads as its fields and their types
            if (st.is_anonymous && !st.is_tuple) {
                std::vector<std::string> fields;
                for (usize i{0}; i < st.fields.size(); ++i) {
                    fields.emplace_back(
                        fmt::format(".{}: {}", st.field_names[i], st.fields[i]->to_string(names)));
                }
                return fmt::format("{}.{{ {} }}", leaf_qualifier(*this), fmt::join(fields, ", "));
            }
            if (!st.is_tuple) {
                return fmt::format(
                    "{}{}", leaf_qualifier(*this), type_kind_display_name(get_kind()));
            }
            // The empty tuple has no `struct { ... }` spelling
            if (st.fields.empty()) {
                return fmt::format("{}@Tuple(&.{{}})", leaf_qualifier(*this));
            }
            const auto elements{st.fields | std::views::transform([names](stdx::option<type&> e) {
                                    return e->to_string(names);
                                })};
            return fmt::format("{}{}struct {{ {} }}",
                               leaf_qualifier(*this),
                               st.is_c_abi ? "extern " : "",
                               fmt::join(elements, ", "));
        },
        [](types::stand_in s) { return std::string{s.name}; },
        [](types::ctor_pattern p) { return std::string{p.display}; },
        [this](const auto&) {
            return fmt::format("{}{}", leaf_qualifier(*this), type_kind_display_name(get_kind()));
        });
}

type_pool::type_pool(ghoti::arena& arena)
    : arena_{arena}, intern_{stdx::make_box<ip::pool>(arena)} {}

type_pool::type_pool(ghoti::arena& arena, const type_pool& parent)
    : arena_{arena}, intern_{stdx::make_box<ip::pool>(arena, parent.intern())} {}

type_pool::~type_pool() = default;

auto type_pool::get_or_emplace(const types::key_t& key) -> gsl::not_null<type*> {
    // An array's elements are as mutable as the path to it, so its type never says `mut`
    if (key.get_kind() == type_kind::ARRAY &&
        (key.get_mut() & types::mut::CONSTANT) != types::mut::CONSTANT) {
        auto constant{key};
        constant.set_mut(key.get_mut() | types::mut::CONSTANT);
        return intern_->type_for(constant);
    }
    return intern_->type_for(key);
}

auto type_pool::get_many_unsafe(usize count) noexcept -> type_span {
    return make_uninit_span<gsl::not_null<type*>>(arena_, count);
}

auto type_pool::get_many_pending(usize count) noexcept -> gsl::span<stdx::option<type&>> {
    return arena_.make_span<stdx::option<type&>>(count);
}

auto type_pool::settle(gsl::span<const stdx::option<type&>> slots) noexcept -> type_span {
    auto types{get_many_unsafe(slots.size())};
    std::ranges::transform(slots, types.begin(), [](stdx::option<type&> slot) {
        return gsl::not_null<type*>{slot.get()};
    });
    return types;
}

auto type_pool::get_many(usize count, type& common_type) noexcept -> type_span {
    auto types{get_many_unsafe(count)};
    for (usize i{0}; i < count; ++i) { types[i] = &common_type; }
    return types;
}

auto type_pool::strip_modifiers(const type& old_type, types::mutability_modifiers mut)
    -> gsl::not_null<type*> {
    auto key{old_type.get_key()};
    key.set_mut(key.get_mut() & ~mut);

    // Resolve here since the type information doesn't contain modifier information
    auto new_type{(*this)[key]};
    new_type->resolve_if<type::data_t>(old_type.get_data());
    new_type->copy_identity_from(old_type);
    return new_type;
}

namespace {

// A self-referential type, like a struct holding a slice of itself, stops at the depth limit
auto holds_type_values_at(const type& t, u32 depth) noexcept -> bool {
    constexpr u32 DEPTH_LIMIT{8};
    if (depth > DEPTH_LIMIT) { return false; }
    // An enum literal has no runtime form either, until it becomes an enum
    if (t.get_kind() == type_kind::ENUM_LITERAL) { return true; }
    const auto& data{t.get_data()};
    // A not-yet-folded `[N]T` or type-constructor call shares the `type` kind without being one
    if (const auto deferred{data.as_opt<types::deferred_array>()}) {
        return holds_type_values_at(deferred->underlying, depth + 1);
    }
    if (t.get_kind() == type_kind::TYPE) { return !data.is<types::deferred_call>(); }

    // An element or field of untyped number has no runtime form
    const auto member{[&](const type& m) {
        return is_comptime_numeric(m.get_kind()) || holds_type_values_at(m, depth + 1);
    }};
    if (const auto arr{data.as_opt<types::array>()}) { return member(arr->underlying); }
    if (const auto slice{data.as_opt<types::slice>()}) { return member(slice->underlying); }
    const auto any_field{[&](gsl::span<stdx::option<type&>> fields) {
        return std::ranges::any_of(fields, [&](stdx::option<type&> f) { return f && member(*f); });
    }};
    if (const auto st{data.as_opt<types::struct_t>()}) { return any_field(st->fields); }
    if (const auto ut{data.as_opt<types::union_t>()}) { return any_field(ut->fields); }
    return false;
}

} // namespace

auto holds_type_values(const type& t) noexcept -> bool { return holds_type_values_at(t, 0); }

auto only_at_comptime(const type& t) noexcept -> bool {
    return is_comptime_numeric(t.get_kind()) || holds_type_values(t);
}

auto is_generic_type(const type& t, bool unmodified) noexcept -> bool {
    const auto kind{t.get_kind()};
    if (kind == type_kind::AUTO) { return true; }

    const auto& data{t.get_data()};
    if (const auto deferred{data.as_opt<types::deferred_array>()}) {
        return is_generic_type(deferred->underlying, unmodified);
    }
    if (kind == type_kind::TYPE) { return true; }

    if (const auto ptr{data.as_opt<types::pointer>()}) {
        return is_generic_type(ptr->underlying, false);
    }
    if (const auto ref{data.as_opt<types::reference>()}) {
        return is_generic_type(ref->underlying, false);
    }
    if (const auto slice{data.as_opt<types::slice>()}) {
        return is_generic_type(slice->underlying, false);
    }
    if (const auto arr{data.as_opt<types::array>()}) {
        return is_generic_type(arr->underlying, false);
    }

    if (kind == type_kind::FUNCTION) {
        // A thin slot may still bind a closure's own type through a `comptime` param
        if (unmodified && !is_erased_fn(t)) { return true; }
        if (const auto fn{data.as_opt<types::function>()}) {
            if (is_generic_type(fn->return_type, false)) { return true; }
            for (const auto p : fn->params) {
                if (is_generic_type(*p, false)) { return true; }
            }
        }
        return false;
    }
    return false;
}

auto is_pinned(const type& t) noexcept -> bool {
    if (t.get_kind() == type_kind::FRAME) { return true; }
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        if (st->is_pinned) { return true; }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (st->fields[i] && is_pinned(*st->fields[i])) { return true; }
        }
        return false;
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields, [](const auto f) { return f && is_pinned(*f); });
    }
    if (const auto arr{t.get_data().as_opt<types::array>()}) { return is_pinned(arr->underlying); }
    return false;
}

namespace {

// One step toward the move-only value `t` holds: its name in `t`, and the part's type
struct held_part {
    std::string step;
    const type& part;
};

// Marked `@[move_only]`, or pinned where it is as a frame or a `@[pinned]` struct is
[[nodiscard]] auto never_copied(const move_only_set& marked, const type& t) noexcept -> bool {
    if (marked.contains(&t) || t.get_kind() == type_kind::FRAME) { return true; }
    const auto st{t.get_data().as_opt<types::struct_t>()};
    return st && st->is_pinned;
}

[[nodiscard]] auto move_only_part(const move_only_set& marked, const type& t)
    -> stdx::option<held_part> {
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i] || !is_move_only(marked, *st->fields[i])) { continue; }
            const auto name{i < st->field_names.size() ? std::string{st->field_names[i]}
                                                       : fmt::format("{}", i)};
            return held_part{fmt::format(".{}", name), *st->fields[i]};
        }
        return stdx::none;
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        for (usize i{0}; i < un->fields.size(); ++i) {
            if (!un->fields[i] || !is_move_only(marked, *un->fields[i])) { continue; }
            const auto name{i < un->field_names.size() ? std::string{un->field_names[i]}
                                                       : fmt::format("{}", i)};
            return held_part{fmt::format(".{}", name), *un->fields[i]};
        }
        return stdx::none;
    }
    if (const auto arr{t.get_data().as_opt<types::array>()};
        arr && is_move_only(marked, arr->underlying)) {
        return held_part{"[..]", arr->underlying};
    }
    return stdx::none;
}

} // namespace

auto is_move_only(const move_only_set& marked, const type& t) noexcept -> bool {
    if (never_copied(marked, t)) { return true; }
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        return std::ranges::any_of(st->fields,
                                   [&](const auto f) { return f && is_move_only(marked, *f); });
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields,
                                   [&](const auto f) { return f && is_move_only(marked, *f); });
    }
    if (const auto arr{t.get_data().as_opt<types::array>()}) {
        return is_move_only(marked, arr->underlying);
    }
    return false;
}

auto move_only_path(const move_only_set& marked, const type& t) -> std::string {
    std::string                path;
    gsl::not_null<const type*> at{&t};
    while (!never_copied(marked, *at)) {
        const auto next{move_only_part(marked, *at)};
        if (!next) { break; }
        path += next->step;
        at = &next->part;
    }
    return path;
}

auto move_only_root(const move_only_set& marked, const type& t) noexcept
    -> stdx::option<const type&> {
    gsl::not_null<const type*> at{&t};
    while (!never_copied(marked, *at)) {
        const auto next{move_only_part(marked, *at)};
        if (!next) { return stdx::none; }
        at = &next->part;
    }
    return *at;
}

auto settle_frame(type& frame, type& layout) -> void {
    auto& storage{*frame.get_data().as<types::frame_t>().storage};
    ASSERT(!storage.layout, "a frame is laid out once");
    storage.layout = layout;
}

auto frame_layout(const type& frame) -> stdx::option<type&> {
    auto& storage{*frame.get_data().as<types::frame_t>().storage};
    if (!storage.layout && storage.on_demand) { std::exchange(storage.on_demand, {})(); }
    return storage.layout;
}

auto bound_interface(type& t) noexcept -> type& {
    if (const auto bound{t.get_data().as_opt<types::bound_t>()}) { return bound->interface; }
    return t;
}

auto pointee_of(const type& t) noexcept -> stdx::option<type&> {
    if (const auto ptr{t.get_data().as_opt<types::pointer>()}) { return ptr->underlying; }
    if (const auto ref{t.get_data().as_opt<types::reference>()}) { return ref->underlying; }
    return stdx::none;
}

auto tuple_of(const type& t) noexcept -> stdx::option<const types::struct_t&> {
    const auto st{t.get_data().as_opt<types::struct_t>()};
    if (!st || !st->is_tuple) { return stdx::none; }
    return *st;
}

auto is_tuple(const type& t) noexcept -> bool { return tuple_of(t).has_value(); }

auto structural_of(const type& t) noexcept -> stdx::option<const types::struct_t&> {
    const auto st{t.get_data().as_opt<types::struct_t>()};
    if (!st || !st->is_anonymous) { return stdx::none; }
    return *st;
}

auto anonymous_struct_of(const type& t) noexcept -> stdx::option<const types::struct_t&> {
    const auto st{structural_of(t)};
    if (!st || st->is_tuple) { return stdx::none; }
    return st;
}

auto vector_of(const type& t) noexcept -> stdx::option<const types::vector&> {
    return t.get_data().as_opt<types::vector>();
}

auto is_vector(const type& t) noexcept -> bool { return t.get_kind() == type_kind::VECTOR; }

auto vector_bits(const types::vector& vec, u32 ptr_bits) noexcept -> u64 {
    const auto& lane{vec.underlying};
    u64         lane_bits{0};
    switch (lane.get_kind()) {
    case type_kind::INT:     lane_bits = int_width(lane); break;
    case type_kind::BOOL:    lane_bits = 1; break;
    case type_kind::ISIZE:
    case type_kind::USIZE:
    case type_kind::POINTER: lane_bits = ptr_bits; break;
    default:                 lane_bits = float_bits(lane.get_kind()); break;
    }
    return lane_bits * vec.len;
}

auto is_array_vector_pair(const type& a, const type& b) noexcept -> bool {
    const auto pair{[](const type& arr_side, const type& vec_side) {
        const auto arr{arr_side.get_data().as_opt<types::array>()};
        const auto vec{vector_of(vec_side)};
        return arr && vec && !arr->null_terminated && arr->len == vec->len &&
               is_same_unqualified(arr->underlying, vec->underlying);
    }};
    return pair(a, b) || pair(b, a);
}

auto vector_lane_rejection(const type& lane) -> stdx::option<std::string> {
    switch (lane.get_kind()) {
    case type_kind::INT: {
        const auto bits{int_width(lane)};
        if (bits == 0) { return "a lane needs at least one bit"; }
        if (bits > 128) { return "integer lanes are at most 128 bits wide"; }
        return stdx::none;
    }
    case type_kind::ISIZE:
    case type_kind::USIZE:
    case type_kind::BOOL:
    case type_kind::F16:
    case type_kind::F32:
    case type_kind::F64:
    case type_kind::F128:    return stdx::none;
    case type_kind::F80:     return "no hardware has 'f80' vectors";
    case type_kind::POINTER: {
        const auto referent{pointee_of(lane)};
        if (is_fat_callable(lane) || (referent && referent->get_kind() == type_kind::DYN)) {
            return "a fat pointer is two words, not one lane";
        }
        return stdx::none;
    }
    default: return "lanes are integers, floats, 'bool', or pointers";
    }
}

auto signature_of(const type& fn_value_type) noexcept -> stdx::option<const types::function&> {
    gsl::not_null<const type*> target{&fn_value_type};
    if (const auto ref{target->get_data().as_opt<types::reference>()}) {
        target = &ref->underlying;
    }
    if (const auto ptr{target->get_data().as_opt<types::pointer>()}) { target = &ptr->underlying; }
    return target->get_data().as_opt<types::function>();
}

auto is_type_parameter_slot(const type& t) noexcept -> bool {
    return t.get_kind() == type_kind::TYPE && !t.get_data().is<types::deferred_array>();
}

auto is_same_unqualified(const type& a, const type& b) noexcept -> bool {
    if (a == b) { return true; }
    if (a.get_kind() != b.get_kind()) { return false; }

    const auto kind{a.get_kind()};
    switch (kind) {
    case type_kind::INT:       return as_integer(a) == as_integer(b);
    case type_kind::BOOL:
    case type_kind::VOID_:
    case type_kind::UNDEFINED:
    case type_kind::NULLPTR:
    case type_kind::TYPE:
    case type_kind::NORETURN:
    case type_kind::POISON:    return true;
    case type_kind::OPAQUE:
    case type_kind::STRUCT:
    case type_kind::UNION:
    case type_kind::ENUM:
    case type_kind::CLOSURE:   {
        // A structural type is its field list, which its `mut` and `volatile` copies share
        const auto fields_a{structural_of(a)};
        const auto fields_b{structural_of(b)};
        if (fields_a || fields_b) {
            return fields_a && fields_b && fields_a->is_tuple == fields_b->is_tuple &&
                   fields_a->is_c_abi == fields_b->is_c_abi &&
                   fields_a->fields.size() == fields_b->fields.size() &&
                   fields_a->fields.data() == fields_b->fields.data() &&
                   fields_a->field_names.data() == fields_b->field_names.data();
        }
        if (a.get_symbol_table_idx_opt() != b.get_symbol_table_idx_opt()) { return false; }
        // Every instance of one type constructor shares its body's scope; a ctor's own template
        // (no instance id) still matches any of them
        const auto id_a{a.get_instance_id()};
        const auto id_b{b.get_instance_id()};
        return !id_a || !id_b || id_a == id_b;
    }
    case type_kind::STAND_IN:
        return a.get_data().as<types::stand_in>().id == b.get_data().as<types::stand_in>().id;
    case type_kind::DYN: {
        const auto d_a{a.get_data().as_opt<types::dyn_t>()};
        const auto d_b{b.get_data().as_opt<types::dyn_t>()};
        if (!d_a || !d_b || &d_a->interface != &d_b->interface) { return false; }
        return std::ranges::equal(d_a->assoc_bindings,
                                  d_b->assoc_bindings,
                                  [](gsl::not_null<type*> x, gsl::not_null<type*> y) {
                                      return x == y || is_same_unqualified(*x, *y);
                                  });
    }
    case type_kind::FRAME:
        return a.get_data().as<types::frame_t>().id == b.get_data().as<types::frame_t>().id;
    case type_kind::BOUND: {
        const auto b_a{a.get_data().as_opt<types::bound_t>()};
        const auto b_b{b.get_data().as_opt<types::bound_t>()};
        if (!b_a || !b_b || &b_a->interface != &b_b->interface) { return false; }
        return std::ranges::equal(b_a->names, b_b->names) &&
               std::ranges::equal(
                   b_a->types, b_b->types, [](gsl::not_null<type*> x, gsl::not_null<type*> y) {
                       return x == y || is_same_unqualified(*x, *y);
                   });
    }
    case type_kind::POINTER: {
        const auto p_a{a.get_data().as_opt<types::pointer>()};
        const auto p_b{b.get_data().as_opt<types::pointer>()};
        if (!p_a || !p_b || p_a->alignment != p_b->alignment) { return false; }
        return is_same_unqualified(p_a->underlying, p_b->underlying);
    }
    case type_kind::REFERENCE: {
        const auto r_a{a.get_data().as_opt<types::reference>()};
        const auto r_b{b.get_data().as_opt<types::reference>()};
        if (!r_a || !r_b) { return false; }
        return is_same_unqualified(r_a->underlying, r_b->underlying);
    }
    case type_kind::SLICE: {
        const auto s_a{a.get_data().as_opt<types::slice>()};
        const auto s_b{b.get_data().as_opt<types::slice>()};
        if (!s_a || !s_b) { return false; }
        return s_a->null_terminated == s_b->null_terminated && s_a->alignment == s_b->alignment &&
               is_same_unqualified(s_a->underlying, s_b->underlying);
    }
    case type_kind::ARRAY: {
        const auto arr_a{a.get_data().as_opt<types::array>()};
        const auto arr_b{b.get_data().as_opt<types::array>()};
        if (!arr_a || !arr_b) { return false; }
        return arr_a->len == arr_b->len && arr_a->null_terminated == arr_b->null_terminated &&
               is_same_unqualified(arr_a->underlying, arr_b->underlying);
    }
    case type_kind::VECTOR: {
        const auto vec_a{vector_of(a)};
        const auto vec_b{vector_of(b)};
        if (!vec_a || !vec_b) { return false; }
        return vec_a->len == vec_b->len &&
               is_same_unqualified(vec_a->underlying, vec_b->underlying);
    }
    case type_kind::FUNCTION: {
        const auto f_a{a.get_data().as_opt<types::function>()};
        const auto f_b{b.get_data().as_opt<types::function>()};
        if (!f_a || !f_b) { return a == b; }
        return f_a->erased == f_b->erased && is_same_fn_signature(a, b);
    }
    default:
        // `c_longdouble` is its own type, apart from the float it's sized as
        if (is_float(kind)) { return is_c_longdouble(a) == is_c_longdouble(b); }
        return is_numeric(kind);
    }
}

auto is_same_fn_signature(const type& a, const type& b) noexcept -> bool {
    const auto f_a{a.get_data().as_opt<types::function>()};
    const auto f_b{b.get_data().as_opt<types::function>()};
    if (!f_a || !f_b) { return a == b; }
    return same_signature(*f_a, *f_b, true);
}

auto is_fn_assignable(const type& src, const type& dest) noexcept -> bool {
    const auto f_src{src.get_data().as_opt<types::function>()};
    const auto f_dest{dest.get_data().as_opt<types::function>()};
    if (!f_src || !f_dest) { return false; }
    if (f_src->erased && !f_dest->erased) { return false; }
    // A trampoline cannot forward C varargs, but it calls code of any convention
    if (f_dest->erased && f_src->is_variadic) { return false; }
    return same_signature(*f_src, *f_dest, !f_dest->erased);
}

auto is_erased_fn(const type& t) noexcept -> bool {
    const auto fn{t.get_data().as_opt<types::function>()};
    return fn && fn->erased;
}

auto fat_callable_fn(const type& t) noexcept -> stdx::option<const types::function&> {
    gsl::not_null<const type*> target{&t};
    if (const auto p{t.get_data().as_opt<types::pointer>()}) { target = &p->underlying; }
    const auto fn{target->get_data().as_opt<types::function>()};
    if (!fn || !fn->erased) { return stdx::none; }
    return *fn;
}

auto is_fat_callable(const type& t) noexcept -> bool { return fat_callable_fn(t).has_value(); }

auto is_assignable(const type& src, const type& dest) noexcept -> bool {
    if (src == dest) { return true; }
    if (src.is_poison() || dest.is_poison()) { return true; }
    if (src.get_kind() == type_kind::UNDEFINED || src.get_kind() == type_kind::NORETURN ||
        src.get_kind() == type_kind::AUTO || dest.get_kind() == type_kind::AUTO) {
        return true;
    }

    // nullptr is assignable to any pointer type, but never to a reference
    if (src.get_kind() == type_kind::NULLPTR) { return dest.get_kind() == type_kind::POINTER; }

    if (is_implicit_widenable(src, dest)) { return true; }
    const auto src_kind{src.get_kind()};
    const auto dest_kind{dest.get_kind()};

    // Whether the literal names a member is checked where its value is known
    if (src_kind == type_kind::ENUM_LITERAL) {
        if (dest_kind == type_kind::ENUM || dest_kind == type_kind::ENUM_LITERAL) { return true; }
        if (const auto ut{dest.get_data().as_opt<types::union_t>()}) { return !ut->is_untagged; }
        return false;
    }

    // A `union(MyEnum)` reads as its tag
    if (const auto ut{src.get_data().as_opt<types::union_t>()};
        ut && ut->tag_enum && dest_kind == type_kind::ENUM &&
        is_same_unqualified(*ut->tag_enum, dest)) {
        return true;
    }

    if (const auto ut{dest.get_data().as_opt<types::union_t>()}) {
        if (ut->is_untagged) {
            for (const auto field : ut->fields) {
                if (is_assignable(src, *field)) { return true; }
            }
        }
    }

    // Only a place reached through a `mut?` parameter has the function's `mut?` mutability
    if (dest.is_poly() && !src.is_poly()) { return false; }

    if (src_kind == dest_kind) {
        if (is_numeric(src_kind)) { return is_same_unqualified(src, dest); }
        switch (src_kind) {
        case type_kind::BOOL:
        case type_kind::VOID_:
        case type_kind::STRUCT:
        case type_kind::UNION:
        case type_kind::ENUM:
        case type_kind::TYPE:
        case type_kind::CLOSURE: return is_same_unqualified(src, dest);
        case type_kind::FUNCTION:
            return is_fn_assignable(src, dest);
            // ^S to ^T must be const correct
        case type_kind::POINTER: {
            const auto p_src{src.get_data().as_opt<types::pointer>()};
            const auto p_dest{dest.get_data().as_opt<types::pointer>()};
            if (!p_src || !p_dest) { return false; }
            if (p_src->underlying.is_constant() && !p_dest->underlying.is_constant()) {
                return false;
            }
            if (src.is_constant() && !dest.is_constant()) { return false; }
            // `^T` -> `^dyn I`: the concrete `T`'s conformance is enforced at coercion lowering.
            if (p_dest->underlying.get_kind() == type_kind::DYN) {
                return is_aggregate(p_src->underlying.get_kind());
            }
            if (p_src->alignment != p_dest->alignment) { return false; }
            if (p_dest->underlying.get_kind() == type_kind::FUNCTION) {
                return is_fn_assignable(p_src->underlying, p_dest->underlying);
            }
            // Only the bare `^opaque` takes any data pointer; a declared opaque takes its own
            if (p_dest->underlying.get_kind() == type_kind::OPAQUE &&
                !p_dest->underlying.get_symbol_table_idx_opt()) {
                return p_src->underlying.get_kind() != type_kind::FUNCTION;
            }
            return is_same_unqualified(p_src->underlying, p_dest->underlying);
        }
        // &S to &T must be const correct
        case type_kind::REFERENCE: {
            const auto r_src{src.get_data().as_opt<types::reference>()};
            const auto r_dest{dest.get_data().as_opt<types::reference>()};
            if (!r_src || !r_dest) { return false; }
            if (r_src->underlying.is_constant() && !r_dest->underlying.is_constant()) {
                return false;
            }
            if (src.is_constant() && !dest.is_constant()) { return false; }
            if (r_dest->underlying.get_kind() == type_kind::DYN) {
                return is_aggregate(r_src->underlying.get_kind());
            }
            return is_same_unqualified(r_src->underlying, r_dest->underlying);
        }
        // []S to []T must be const and null term correct
        case type_kind::SLICE: {
            const auto s_src{src.get_data().as_opt<types::slice>()};
            const auto s_dest{dest.get_data().as_opt<types::slice>()};
            if (!s_src || !s_dest) { return false; }
            if (s_dest->null_terminated && !s_src->null_terminated) { return false; }
            if (s_src->alignment != s_dest->alignment) { return false; }
            if (s_src->underlying.is_constant() && !s_dest->underlying.is_constant()) {
                return false;
            }
            if (src.is_constant() && !dest.is_constant()) { return false; }
            return is_same_unqualified(s_src->underlying, s_dest->underlying) ||
                   ref_elem_decays_to_ptr(s_src->underlying, s_dest->underlying);
        }
        case type_kind::ARRAY: {
            const auto a_src{src.get_data().as_opt<types::array>()};
            const auto a_dest{dest.get_data().as_opt<types::array>()};
            if (!a_src || !a_dest) { return false; }
            if (a_src->len != a_dest->len || a_src->null_terminated != a_dest->null_terminated) {
                return false;
            }
            // Arrays are values: assignment copies, so element constness never blocks the copy
            return is_elem_value_copyable(a_src->underlying, a_dest->underlying);
        }
        case type_kind::VECTOR: return is_same_unqualified(src, dest);
        default:                break;
        }
    }

    // `[N]T` and `@Vector(N, T)` convert to each other by value
    if ((src_kind == type_kind::ARRAY && dest_kind == type_kind::VECTOR) ||
        (src_kind == type_kind::VECTOR && dest_kind == type_kind::ARRAY)) {
        return is_array_vector_pair(src, dest);
    }

    // A closure erases into a `fn(...)` / `^fn(...)` of the same call shape
    if (src_kind == type_kind::CLOSURE && is_fat_callable(dest)) {
        const auto cl{src.get_data().as_opt<types::closure_t>()};
        const auto p_dest{dest.get_data().as_opt<types::pointer>()};
        return cl && is_same_fn_signature(cl->signature, p_dest ? p_dest->underlying : dest);
    }

    // Function to Function Pointer coercion: fn(...) -> ^fn(...) / ^mut fn(...)
    if (src_kind == type_kind::FUNCTION && dest_kind == type_kind::POINTER) {
        if (const auto p_dest{dest.get_data().as_opt<types::pointer>()}) {
            if (p_dest->underlying.get_kind() == type_kind::FUNCTION) {
                return is_fn_assignable(src, p_dest->underlying);
            }
        }
    }

    return false;
}

auto contains_poly(const type& t) noexcept -> bool {
    if (t.is_poly()) { return true; }
    const auto& data{t.get_data()};
    if (const auto p{data.as_opt<types::pointer>()}) { return contains_poly(p->underlying); }
    if (const auto r{data.as_opt<types::reference>()}) { return contains_poly(r->underlying); }
    if (const auto sl{data.as_opt<types::slice>()}) { return contains_poly(sl->underlying); }
    if (const auto ar{data.as_opt<types::array>()}) { return contains_poly(ar->underlying); }
    return false;
}

} // namespace ghoti::sema
