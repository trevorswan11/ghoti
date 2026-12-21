#pragma once

#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/expression.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"

namespace ghoti::sema {

// Bit width of `t` when used as a field of a bit-packed `packed struct`/`packed union`, or
// none when `t` is not packed-eligible. `ptr_bits` sizes pointer-like fields.
[[nodiscard]] auto packed_field_bits(const type& t, u32 ptr_bits) noexcept -> stdx::option<u32>;

// Total backing width `N` of a bit-packed `packed struct`: the sum of its field widths.
// None if any field is ineligible or the sum exceeds `MAX_INT_BITS`.
[[nodiscard]] auto packed_backing_bits(const types::struct_t& s, u32 ptr_bits) noexcept
    -> stdx::option<u32>;

// LSB-first bit offset of field `idx` in a bit-packed `packed struct`.
[[nodiscard]] auto packed_field_offset(const types::struct_t& s, usize idx, u32 ptr_bits) noexcept
    -> u32;

// Backing width `N` of a bit-packed `packed union`: the width of its widest field.
//  None if any field is ineligible or `N` exceeds `MAX_INT_BITS`.
[[nodiscard]] auto packed_union_backing_bits(const types::union_t& u, u32 ptr_bits) noexcept
    -> stdx::option<u32>;

// A data field found by name on a `struct`/`union`
struct field_lookup_result {
    usize index;
    type& field_type;
};
// Whether field `idx` of a struct or union is `@[flatten]`
[[nodiscard]] auto is_flattened_field(const type& aggregate, usize idx) noexcept -> bool;
[[nodiscard]] auto find_aggregate_field(type& denoted, std::string_view name) noexcept
    -> stdx::option<field_lookup_result>;

// The declared name of each field or variant in `items`
template <typename Item>
[[nodiscard]] auto
declared_names(ghoti::arena& arena, const mod::module_t& owner, gsl::span<const Item> items)
    -> gsl::span<const std::string_view> {
    auto names{arena.make_span<std::string_view>(items.size())};
    for (usize i{0}; i < items.size(); ++i) {
        names[i] = owner.ast.get_as<ast::identifier_expr>(items[i].name).name;
    }
    return names;
}

// `t` as a tuple, `struct { T0, T1 }`, when it is one
[[nodiscard]] auto tuple_of(const type& t) noexcept -> stdx::option<const types::struct_t&>;
[[nodiscard]] auto is_tuple(const type& t) noexcept -> bool;
// `t` as a structural struct when it is one: a tuple, or an anonymous struct
[[nodiscard]] auto structural_of(const type& t) noexcept -> stdx::option<const types::struct_t&>;
// `t` as the anonymous struct an untyped `.{ .a = x }` has, when it is one
[[nodiscard]] auto anonymous_struct_of(const type& t) noexcept
    -> stdx::option<const types::struct_t&>;

} // namespace ghoti::sema
