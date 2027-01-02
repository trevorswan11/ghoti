#include "types/conversions.hh"

#include <algorithm>
#include <ranges>
#include <string>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "types/aggregates.hh"
#include "types/callables.hh"
#include "types/names.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/vectors.hh"

namespace ghoti::types {

namespace {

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

// How much a view may be written through: not at all, as its `mut?` parameter allows, or freely
[[nodiscard]] auto access_of(const type& view) noexcept -> u8 {
    return view.is_poly() ? 1 : view.is_constant() ? 0 : 2;
}

// What counts as gaining access
struct access_rules {
    // A `mut?` may stand for either, where a call settles which
    bool settles_poly{false};
    // What a writable view leads to is a slot others read, which may hold no less than they expect
    bool keeps_slots{true};
};

// Whether a `from` used as a `to` could write what it couldn't, `exact` inside a writable view
[[nodiscard]] auto
gains_access(const type& from, const type& to, access_rules rules, bool exact) noexcept -> bool {
    if (from == to || from.get_kind() != to.get_kind()) { return false; }
    // Whether `from` or what it leads to gains it, for a kind whose data is an `Of`
    const auto within{[&]<typename Of>(bool is_view) {
        bool inner{exact};
        if (is_view) {
            const auto had{access_of(from)};
            const auto has{access_of(to)};
            const bool settled{rules.settles_poly && (had == 1 || has == 1)};
            if (!settled && (has > had || (exact && has < had))) { return true; }
            inner = exact || (rules.keeps_slots && has > 0);
        }
        const auto a{from.get_data().as_opt<Of>()};
        const auto b{to.get_data().as_opt<Of>()};
        return a && b && gains_access(a->underlying, b->underlying, rules, inner);
    }};
    switch (from.get_kind()) {
    case type_kind::POINTER:   return within.template operator()<types::pointer>(true);
    case type_kind::REFERENCE: return within.template operator()<types::reference>(true);
    case type_kind::SLICE:     return within.template operator()<types::slice>(true);
    case type_kind::ARRAY:     return within.template operator()<types::array>(false);
    default:                   return false;
    }
}

// Whether two functions ask and give the same access, each able to stand for the other
[[nodiscard]] auto same_access(const types::function& a, const types::function& b) noexcept
    -> bool {
    const auto same{[](const type& x, const type& y) {
        return !gains_access(x, y, {}, false) && !gains_access(y, x, {}, false);
    }};
    return std::ranges::all_of(
               std::views::zip(a.params, b.params),
               [&](const auto& pair) { return same(*std::get<0>(pair), *std::get<1>(pair)); }) &&
           same(a.return_type, b.return_type);
}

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
    if (is_same_unqualified(from, to) && may_write_more(from, to) &&
        !gains_access(from, to, {.settles_poly = true, .keeps_slots = false}, false)) {
        return std::string{"a write through it could store what may only be read where its owner "
                           "expects what may be written"};
    }
    if (is_same_unqualified(from, to) || is_implicit_widenable(from, to)) { return stdx::none; }

    // The same signature called another way, which only a trampoline into a `dyn Fn` bridges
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
            : f_to->conv == ast::calling_convention::AUTO
                ? std::string{"; a pointer to it is typed `extern fn(...)`"}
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

auto is_array_vector_pair(const type& a, const type& b) noexcept -> bool {
    const auto pair{[](const type& arr_side, const type& vec_side) {
        const auto arr{arr_side.get_data().as_opt<types::array>()};
        const auto vec{vector_of(vec_side)};
        return arr && vec && !arr->null_terminated && arr->len == vec->len &&
               is_same_unqualified(arr->underlying, vec->underlying);
    }};
    return pair(a, b) || pair(b, a);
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
        const auto n_a{a.get_data().as_opt<types::negated_t>()};
        const auto n_b{b.get_data().as_opt<types::negated_t>()};
        if (n_a || n_b) { return n_a && n_b && &n_a->interface == &n_b->interface; }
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
        if (p_a->to_fn_slot != p_b->to_fn_slot) { return false; }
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
        return f_a->erased == f_b->erased && is_same_fn_signature(a, b) && same_access(*f_a, *f_b);
    }
    default:
        // `c_longdouble` is its own type, apart from the float it's sized as
        if (is_float(kind)) { return is_c_longdouble(a) == is_c_longdouble(b); }
        return is_numeric(kind);
    }
}

auto serves_as(const type& from, const type& to) noexcept -> bool {
    if (from == to) { return true; }
    const auto f_from{from.get_data().as_opt<types::function>()};
    const auto f_to{to.get_data().as_opt<types::function>()};
    if (f_from && f_to) { return f_from->erased == f_to->erased && is_fn_assignable(from, to); }

    // A `^fn` is the function itself, where a pointer to memory holding one is a slot
    const auto p_from{from.get_data().as_opt<types::pointer>()};
    const auto p_to{to.get_data().as_opt<types::pointer>()};
    if (p_from && p_to && !p_from->to_fn_slot && !p_to->to_fn_slot &&
        p_from->underlying.get_kind() == type_kind::FUNCTION &&
        p_to->underlying.get_kind() == type_kind::FUNCTION) {
        return (!from.is_constant() || to.is_constant()) && p_from->alignment == p_to->alignment &&
               serves_as(p_from->underlying, p_to->underlying);
    }

    // A view that only reads can't replace the callable it leads to, which has only to serve
    if (to.is_constant() && !to.is_poly() && from.get_kind() == to.get_kind()) {
        const auto r_from{from.get_data().as_opt<types::reference>()};
        const auto r_to{to.get_data().as_opt<types::reference>()};
        if (r_from && r_to) { return serves_as(r_from->underlying, r_to->underlying); }
        if (p_from && p_to) {
            return p_from->alignment == p_to->alignment && p_from->to_fn_slot == p_to->to_fn_slot &&
                   serves_as(p_from->underlying, p_to->underlying);
        }
        const auto s_from{from.get_data().as_opt<types::slice>()};
        const auto s_to{to.get_data().as_opt<types::slice>()};
        if (s_from && s_to) {
            return s_from->null_terminated == s_to->null_terminated &&
                   s_from->alignment == s_to->alignment &&
                   serves_as(s_from->underlying, s_to->underlying);
        }
    }
    return is_same_unqualified(from, to) && !gains_access(from, to, {}, false);
}

auto may_write_more(const type& from, const type& to) noexcept -> bool {
    return gains_access(from, to, {.settles_poly = true}, false);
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
    if ((!f_dest->erased && f_src->conv != f_dest->conv) ||
        f_src->is_variadic != f_dest->is_variadic ||
        f_src->params.size() != f_dest->params.size()) {
        return false;
    }
    // It takes all that a caller of `dest` gives, and gives no less than `dest` promises
    return std::ranges::all_of(std::views::zip(f_dest->params, f_src->params),
                               [](const auto& pair) {
                                   return serves_as(*std::get<0>(pair), *std::get<1>(pair));
                               }) &&
           serves_as(f_src->return_type, f_dest->return_type);
}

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
        if (may_write_more(src, dest)) { return false; }
        // The callables behind a view that only reads have only to serve as those it asks for
        const bool is_view{src_kind == type_kind::POINTER || src_kind == type_kind::REFERENCE ||
                           src_kind == type_kind::SLICE};
        if (is_view && dest.is_constant() && serves_as(src, dest)) { return true; }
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

            // Memory holding a `fn` is read for the callable a `^fn` is, which has no such memory
            if (p_dest->to_fn_slot) {
                return p_src->to_fn_slot &&
                       is_same_unqualified(p_src->underlying, p_dest->underlying);
            }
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

} // namespace ghoti::types
