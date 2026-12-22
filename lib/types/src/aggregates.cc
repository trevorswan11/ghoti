#include "types/aggregates.hh"

#include <algorithm>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::types {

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
            const auto len{arr->len.known()};
            if (const auto elem{packed_field_bits(arr->underlying, ptr_bits)}; elem && len) {
                const u64 total{static_cast<u64>(*elem) * *len};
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

} // namespace ghoti::types
