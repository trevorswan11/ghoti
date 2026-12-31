#include "types.hh"

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/primitive.hh"
#include "callables.hh"
#include "decls.hh"
#include "generics.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/semantics.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "target/c_abi.hh"
#include "target/info.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/vectors.hh"

namespace ghoti::sema::analysis {

namespace {

// Two's-complement `u32` limbs, least significant first, packed into one `u128`
[[nodiscard]] auto limbs_value(gsl::span<const u32> limbs) noexcept -> u128 {
    u128 value{0};
    for (usize i{0}; i < limbs.size() && i < 4; ++i) {
        value |= static_cast<u128>(limbs[i]) << (32U * i);
    }

    return value;
}

// Every limb, for a literal wider than 128 bits
[[nodiscard]] auto wide_limbs_value(gsl::span<const u32> limbs) -> big_int {
    std::vector<u64> words((limbs.size() + 1) / 2);
    for (usize i{0}; i < limbs.size(); ++i) {
        words[i / 2] |= static_cast<u64>(limbs[i]) << (32U * (i % 2));
    }

    return big_int::from_words(words, words.size() * 64, false);
}

} // namespace

auto intern_int(ip::pool& pool, const big_int& value, types::type& type) -> ip::index {
    if (const auto small{value.to_i128()}) {
        if (*small >= static_cast<i128>(std::numeric_limits<i64>::min()) &&
            *small <= static_cast<i128>(std::numeric_limits<i64>::max())) {
            return pool.intern(static_cast<i64>(*small), type);
        }

        if (*small >= 0 && *small <= static_cast<i128>(std::numeric_limits<u64>::max())) {
            return pool.intern(static_cast<u64>(*small), type);
        }

        return pool.intern(*small, type);
    }

    if (const auto wide{value.to_u128()}) { return pool.intern(*wide, type); }
    return pool.intern(value, type);
}

auto intern_length(ip::pool& pool, const types::element_count& len, types::type& type)
    -> ip::index {
    if (const auto known{len.known()}) { return intern_int(pool, big_int{u128{*known}}, type); }
    return pool.intern(ip::undefined_value{.name = len.name(), .id = len.id()}, type);
}

auto float_of_int(const big_int& value, float_format format) -> f128 {
    if (const auto small{value.to_i128()}) {
        return gir::semantics::float_from_int(
            {.bits = 128, .is_signed = true}, static_cast<u128>(*small), format);
    }

    if (const auto wide{value.to_u128()}) {
        return gir::semantics::float_from_int({.bits = 128, .is_signed = false}, *wide, format);
    }

    // Past every format's exponent range the value is infinite, so its digits are never written
    constexpr u64 F128_MAX_BITS{16'385};
    if (value.signed_bits() > F128_MAX_BITS) { return f128::infinity(value.is_negative()); }

    // Past 128 bits the digits round once, as a literal's do
    return f128::parse(value.to_string(), format).value;
}

auto wrap_int(const big_int& value, u64 bits, bool is_signed) -> big_int {
    return big_int::from_words(value.to_words(bits), bits, is_signed);
}

auto type_checks::analyze_int_value(inst_id inst) -> result<operand> {
    const big_int value{static_cast<u128>(a_.mod().data_of(inst).int_value)};
    return intern_int(a_.comp_.constants(), value, a_.builtin(types::type_kind::COMPTIME_INT));
}

auto type_checks::negated_to_fit(inst_id inst, const big_int& value, const types::type& type) const
    -> bool {
    const inst_id next{std::to_underlying(inst) + 1};
    if (std::to_underlying(next) >= a_.mod().instruction_count() ||
        a_.mod().tag_of(next) != tag::neg) {
        return false;
    }

    return a_.mod().data_of(next).un.operand == inst_ref(inst) &&
           types::comptime_int_fits(-value, type, a_.comp_.ptr_bits());
}

auto type_checks::analyze_int_lit(inst_id inst) -> result<operand> {
    auto          rec{a_.record(inst)};
    const auto    limbs{rec.words_field()};
    const auto    width{rec.index_field()};
    const auto    bits{rec.u32_field()};
    const auto&   src{a_.src_of(inst)};
    const big_int value{(bits & flags::INT_BIG) != 0 ? wide_limbs_value(limbs)
                                                     : big_int{limbs_value(limbs)}};
    const bool    is_signed{(bits & flags::INT_SIGNED) != 0};
    auto&         ctx{a_.comp_.ctx()};
    const bool    sized{(bits & flags::INT_SIZE) != 0};

    // An unsuffixed character is an untyped integer that defaults to a code point's width
    if (!sized && !width) {
        auto& untyped{(bits & flags::INT_CHAR) != 0 ? ctx.get_char_constant()
                                                    : a_.builtin(types::type_kind::COMPTIME_INT)};
        return intern_int(a_.comp_.constants(), value, untyped);
    }

    auto& type{sized ? a_.builtin(is_signed ? types::type_kind::ISIZE : types::type_kind::USIZE)
                     : ctx.get_int(static_cast<u16>(*width), is_signed)};
    if (!types::comptime_int_fits(value, type, a_.comp_.ptr_bits()) &&
        !negated_to_fit(inst, value, type)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::LITERAL_OUT_OF_RANGE,
                               messages::literal_out_of_range(ctx, type));
    }

    return intern_int(a_.comp_.constants(), value, type);
}

auto type_checks::analyze_float_lit(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto bits{f128::from_bits(limbs_value(rec.words_field()))};
    const auto suffix{
        rec.index_field().transform([](u32 f) { return static_cast<float_format>(f); })};

    // An untyped literal is kept in quad precision
    const auto node{a_.src_of(inst).as_opt<ast::node_id>()};
    const auto lit{!suffix && node ? a_.u_.source->ast.get_as_opt<ast::float_literal_expr>(*node)
                                   : stdx::none};
    std::array<f128, 4> narrowed{};
    bool                rounds_twice{false};
    if (lit) {
        for (const auto format :
             {float_format::HALF, float_format::SINGLE, float_format::DOUBLE, float_format::X87}) {
            narrowed.at(std::to_underlying(format)) = lit->value_in(format);
            rounds_twice |= !(narrowed.at(std::to_underlying(format)) == bits.round_to(format));
        }
    }

    auto& type{[&] -> types::type& {
        if (!suffix) { return a_.builtin(types::type_kind::COMPTIME_FLOAT); }
        switch (*suffix) {
        case float_format::HALF:   return a_.builtin(types::type_kind::F16);
        case float_format::SINGLE: return a_.builtin(types::type_kind::F32);
        case float_format::DOUBLE: return a_.builtin(types::type_kind::F64);
        case float_format::X87:    return a_.builtin(types::type_kind::F80);
        case float_format::QUAD:   return a_.builtin(types::type_kind::F128);
        }
        UNREACHABLE("Every float format names a type");
    }()};
    // A suffixed literal past its type's range is an infinity
    const auto index{gir::value::constant(a_.comp_.constants(), bits, type).constant_index()};
    if (lit) {
        a_.comp_.note_literal_digits(
            index, rounds_twice ? stdx::option<std::array<f128, 4>>{narrowed} : stdx::none);
    }
    return index;
}

auto type_checks::analyze_int_type(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto bits{rec.u32_field()};
    const auto is_signed{(rec.u32_field() & 1U) != 0};
    return a_.interned_type(a_.comp_.ctx().get_int(static_cast<u16>(bits), is_signed));
}

namespace {

// The mutability a container type's flags spell
[[nodiscard]] auto container_mutability(u32 bits) noexcept -> types::mutability_modifiers {
    if ((bits & flags::POLY) != 0) { return types::mut::POLY; }
    auto mut{(bits & flags::MUT) != 0 ? types::mut::MUTABLE : types::mut::CONSTANT};

    // `mut?` is the enclosing function's mutability, which each call supplies
    if ((bits & flags::POLY) != 0) { mut = types::mut::POLY; }
    if ((bits & flags::VOLATILE) != 0) { mut = mut | types::mut::VOLATILE; }
    return mut;
}

} // namespace

auto type_checks::analyze_elem_type(inst_id inst, tag t) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    auto&       elem{*TRY(a_.resolve_type(*rec.ref_field(), src))};
    const auto  bits{rec.u32_field()};
    // `volatile T` is written like a pointer's modifier but names `T` itself, qualified
    if ((bits & flags::VOLATILE) != 0 && t == tag::ptr_type) {
        const auto name{a_.comp_.ctx().type_display_name(elem)};
        const auto illegal{[&](std::string message) {
            return a_.comp_.report(
                a_.u_, src, sema::error::ILLEGAL_VOLATILE_QUALIFIER, std::move(message));
        }};
        if (types::pointee_of(elem) || elem.get_kind() == types::type_kind::SLICE) {
            return illegal(fmt::format("`volatile` can't qualify '{}' itself; to make what it "
                                       "reaches volatile, put `volatile` after its `^`, `&`, or "
                                       "`[]` (`^volatile T`)",
                                       name));
        }
        if (elem.get_kind() == types::type_kind::ARRAY) {
            return illegal(fmt::format("`volatile` on an array qualifies its elements; write "
                                       "`[N]volatile T` instead of `volatile {}`",
                                       name));
        }
        if (elem.is_volatile()) { return illegal(fmt::format("'{}' is already volatile", name)); }
        return a_.interned_type(*a_.comp_.ctx().pool.with_volatile(elem, true));
    }

    if ((bits & flags::VOLATILE) != 0 && t == tag::ref_type) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_VOLATILE_QUALIFIER,
            "A reference can't be volatile; read through a `^volatile T` instead");
    }

    // A `Ctor(auto)` element is checked where the whole type is used
    const bool pattern{elem.get_data().is<types::ctor_pattern>() ||
                       (a_.reads_pattern_ && comp::generics::holds_auto(elem))};

    // A slice's elements are stored by value, which a pointer or reference's pointee isn't
    if ((t == tag::slice_type && !pattern) || elem.get_kind() == types::type_kind::INTERFACE) {
        TRY(check_storable(elem, src));
    }
    if (t == tag::slice_type) { TRY(check_element(elem, *a_.record(inst).ref_field(), src)); }

    auto&                          ctx{a_.comp_.ctx()};
    const auto                     mut{container_mutability(bits)};
    stdx::option<types::alignment> alignment;
    if (a_.mod().tag_of(inst) == tag::ptr_type_aligned ||
        a_.mod().tag_of(inst) == tag::slice_type_aligned) {
        auto aligned{a_.record(inst)};
        aligned.skip_ref().skip_u32();
        alignment = TRY(alignment_of(*aligned.ref_field(), src));
    }

    // `&fn(...)` borrows the same callable that a bare `fn(...)` already is
    const auto elem_inst{as_inst(*a_.record(inst).ref_field())};
    if (t == tag::ref_type && elem_inst && a_.mod().tag_of(*elem_inst) == tag::fn_type) {
        return a_.interned_type(elem);
    }

    if (t == tag::slice_type) { TRY(resolve_anonymous_element(elem, src)); }
    if (t == tag::slice_type && (bits & flags::SENTINEL) != 0) {
        TRY(check_sentinel_element(elem, src));
    }

    switch (t) {
    case tag::ptr_type: return a_.interned_type(ctx.get_pointer(mut, elem, alignment));
    case tag::ref_type: return a_.interned_type(ctx.get_reference(mut, elem));
    default:
        return a_.interned_type(ctx.get_slice(mut, (bits & flags::SENTINEL) != 0, elem, alignment));
    }
}

auto type_checks::alignment_of(ref value_ref, const source& src) -> result<types::alignment> {
    const auto value{TRY(a_.resolve_value(value_ref, src))};
    const auto known{a_.comptime_value(value)};
    return checked_alignment(known ? int_of(a_.comp_.constants(), *known) : stdx::none, src);
}

auto type_checks::checked_alignment(stdx::option<big_int> number, const source& src)
    -> result<types::alignment> {
    const auto small{number ? number->to_i128() : stdx::none};
    if (!small || *small <= 0 || *small > (i128{1} << 29) || (*small & (*small - 1)) != 0) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "An `align(n)` takes a power of two known at compile time");
    }
    return types::make_alignment(static_cast<u64>(*small));
}

auto type_checks::analyze_fn_type(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  params{rec.refs_field()};
    const auto  names{rec.count()};
    for (u32 i{0}; i < names; ++i) { rec.skip_str(); }
    const auto ret{*rec.ref_field()};
    const auto conv{static_cast<ast::calling_convention>(rec.u32_field())};
    const auto bits{rec.u32_field()};
    const bool is_extern{(bits & flags::EXTERN_FN) != 0};
    // An `impl Fn(...)` bound is a compile-time contract, which any callable may meet
    const bool is_pattern{(bits & flags::IMPL_FN) != 0};
    const bool is_erased{is_pattern || (bits & flags::DYN_FN) != 0};

    const bool explicit_conv{(bits & flags::EXPLICIT_CONV) != 0};
    if (!is_extern && explicit_conv) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::CALLCONV_REQUIRES_EXTERN_FN,
            "`callconv(...)` only applies to an `extern fn(...)` type; `fn(...)` "
            "and `dyn Fn(...)` have ghoti's own calling convention");
    }
    if (is_extern && explicit_conv && conv == ast::calling_convention::AUTO) {
        return a_.comp_.report(
            a_.u_, src, sema::error::EXTERN_FN_AUTO_CALLCONV, std::string{EXTERN_FN_AUTO});
    }

    // Neither end of a function type may be inferred or have no size
    const auto check{
        [&](types::type& type, const source& at, std::string_view end) -> result<void> {
            if (type.get_kind() == types::type_kind::AUTO && !is_pattern && !a_.reads_pattern_) {
                return a_.comp_.report(a_.u_,
                                       at,
                                       sema::error::ILLEGAL_AUTO_USAGE,
                                       fmt::format("Function types cannot have 'auto' {}", end));
            }

            if (a_.reads_pattern_ && comp::generics::holds_auto(type)) { return {}; }
            return check_passable(type, at);
        }};

    auto&      ctx{a_.comp_.ctx()};
    const auto param_types{ctx.pool.get_many_unsafe(params.size())};
    for (usize i{0}; i < params.size(); ++i) {
        const auto& at{as_inst(params[i]) ? a_.src_of(*as_inst(params[i])) : src};
        auto&       type{*TRY(a_.resolve_type(params[i], at))};
        TRY(check(type, at, "parameter types"));
        param_types[i] = &type;
    }

    const auto& ret_src{as_inst(ret) ? a_.src_of(*as_inst(ret)) : src};
    auto&       return_type{*TRY(a_.resolve_type(ret, ret_src))};
    TRY(check(return_type, ret_src, "return type"));
    auto& fn_type{
        ctx.get_function(param_types, return_type, (bits & flags::VARIADIC) != 0, conv, is_erased)};
    if (is_extern) { TRY(check_c_abi_model(fn_type, src)); }
    return a_.interned_type(fn_type);
}

auto type_checks::analyze_tuple_type(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  refs{rec.refs_field()};
    const auto  bits{rec.u32_field()};
    const bool  spreads{(bits & flags::TUPLE_SPREAD) != 0};

    std::vector<gsl::not_null<types::type*>> elements;
    for (usize i{0}; i < refs.size(); ++i) {
        const auto& at{as_inst(refs[i]) ? a_.src_of(*as_inst(refs[i])) : src};
        if (!spreads || i + 1 != refs.size()) {
            elements.emplace_back(TRY(a_.resolve_type(refs[i], at)));
            continue;
        }

        const auto value{TRY(a_.resolve(refs[i], at))};
        const auto pack{value.as_opt<pack_ref>()};
        if (!pack) {
            return a_.comp_.report(a_.u_,
                                   at,
                                   sema::error::PACK_EXPANSION_MISPLACED,
                                   "'...' in a tuple type may only expand a pack of types");
        }
        for (const auto& element : a_.packs_[pack->index]) {
            elements.emplace_back(TRY(a_.denoted_type(element, at)));
        }
    }

    return a_.interned_type(*TRY(tuple_type(elements, (bits & flags::AGG_EXTERN) != 0, src)));
}

auto type_checks::structural_field(types::type&     type,
                                   std::string_view label,
                                   bool             is_extern,
                                   const source&    src) -> result<gsl::not_null<types::type*>> {
    auto& field{*a_.comp_.ctx().pool.value_type(type)};
    if (field.is_poison()) { return stdx::err{stop::POISON}; }
    if (a_.reads_pattern_ && comp::generics::holds_auto(field)) { return &field; }
    if (field.get_kind() == types::type_kind::AUTO) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_AUTO_USAGE,
                               fmt::format("{} cannot have type 'auto'", label));
    }
    TRY(check_storable(field, src));
    TRY(check_inhabited(field, src));
    if (is_extern) { TRY(check_extern_field(field, "struct", label, src)); }
    TRY(require_held_fields(field, src));
    return &field;
}

auto type_checks::tuple_type(gsl::span<const gsl::not_null<types::type*>> elements,
                             bool                                         is_extern,
                             const source& src) -> result<gsl::not_null<types::type*>> {
    std::vector<gsl::not_null<types::type*>> held;
    for (usize i{0}; i < elements.size(); ++i) {
        held.emplace_back(TRY(
            structural_field(*elements[i], fmt::format("Tuple element {}", i), is_extern, src)));
    }
    return &a_.comp_.ctx().get_tuple(held, is_extern);
}

auto type_checks::anonymous_struct_type(gsl::span<const std::string_view>            names,
                                        gsl::span<const gsl::not_null<types::type*>> fields,
                                        const source& src) -> result<gsl::not_null<types::type*>> {
    std::vector<gsl::not_null<types::type*>> held;
    for (usize i{0}; i < fields.size(); ++i) {
        held.emplace_back(
            TRY(structural_field(*fields[i], fmt::format("Field '{}'", names[i]), false, src)));
    }
    return &a_.comp_.ctx().get_anonymous_struct(names, held);
}

auto type_checks::holds_resolving(const types::type& type) -> bool {
    const types::type* held{&type};
    while (const auto arr{held->get_data().as_opt<types::array>()}) { held = &arr->underlying; }
    if (const auto fields{types::structural_of(*held)}) {
        return std::ranges::any_of(
            fields->fields, [&](stdx::option<types::type&> e) { return holds_resolving(*e); });
    }
    const auto n{a_.comp_.nominal_of(*held)};
    return n && n->state == nominal_state::FIELDS_RESOLVING;
}

auto type_checks::require_held_fields(types::type& type, const source& src) -> result<void> {
    types::type* held{&type};
    while (const auto arr{held->get_data().as_opt<types::array>()}) { held = &arr->underlying; }
    if (const auto fields{types::structural_of(*held)}) {
        for (const auto element : fields->fields) { TRY(require_held_fields(*element, src)); }
        return {};
    }

    // A type still resolving its own fields is sized once it has them
    const auto n{a_.comp_.nominal_of(*held)};
    if (!n || n->state == nominal_state::FIELDS_RESOLVING) { return {}; }
    return a_.comp_.require_fields(a_.u_, src, *held);
}

auto type_checks::resolve_anonymous_element(types::type& elem, const source& src) -> result<void> {
    // An element type written in the slice or array, as `[]struct { ... }`, has nothing else to
    // resolve it, though a field needs no layout of a slice's elements, which may still be
    // resolving, and resolves an array's elements itself
    if (a_.comp_.resolving_fields()) { return {}; }
    types::type* held{&elem};
    while (const auto arr{held->get_data().as_opt<types::array>()}) { held = &arr->underlying; }
    const auto n{a_.comp_.nominal_of(*held)};
    if (!n || n->state != nominal_state::DECLARED || !a_.comp_.is_anonymous(*held)) { return {}; }
    return a_.comp_.require_fields(a_.u_, src, *held);
}

auto type_checks::analyze_array_type(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  len_ref{rec.ref_field()};
    const auto  elem_ref{*rec.ref_field()};
    auto&       elem{*TRY(a_.resolve_type(elem_ref, src))};
    const auto  bits{rec.u32_field()};
    if (!len_ref) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "`[_]` takes its length from the items of an initializer it starts");
    }
    const auto len{TRY(array_length(*len_ref, src))};
    TRY(resolve_anonymous_element(elem, src));
    const bool pattern{elem.get_data().is<types::ctor_pattern>() ||
                       (a_.reads_pattern_ && comp::generics::holds_auto(elem))};
    if (!pattern) {
        TRY(check_storable(elem, src));
        TRY(check_inhabited(elem, src));
    }
    TRY(check_element(elem, elem_ref, src));
    if ((bits & flags::SENTINEL) != 0) { TRY(check_sentinel_element(elem, src)); }

    // Past 2^48 bytes no target can address the array, and sizes start overflowing
    constexpr u128 MAX_ARRAY_BYTES{u128{1} << 48U};
    const bool     scalar{types::is_numeric(elem.get_kind()) ||
                          elem.get_kind() == types::type_kind::BOOL ||
                          elem.get_kind() == types::type_kind::POINTER};
    const auto     elem_bytes{scalar ? gir::size_of(elem, a_.comp_.ctx().target_info.layout)
                                     : usize{1}};
    const u128     count{len.known().value_or(0)};
    if (count > MAX_ARRAY_BYTES || count * u128{elem_bytes} > MAX_ARRAY_BYTES) {
        return a_.comp_.report(a_.u_, src, sema::error::TYPE_MISMATCH, "Array type is too large");
    }

    return a_.interned_type(a_.comp_.ctx().get_array(
        container_mutability(bits), (bits & flags::SENTINEL) != 0, len, elem));
}

auto type_checks::array_length(ref len_ref, const source& src) -> result<types::element_count> {
    const auto known{[&] -> result<operand> {
        const auto scope{a_.comptime_scope()};
        return a_.reevaluate(len_ref, src);
    }()};
    if (!known && known.error() == stop::RUNTIME) {
        return a_.comp_.report_runtime_need(
            a_.u_,
            stdx::none,
            sema::error::COMPTIME_EVALUATION_FAILED,
            "An array's length must be known at compile time; this one reads a runtime value");
    }

    const auto len{TRY(known)};
    if (const auto written{a_.comptime_value(len)};
        a_.reads_pattern_ && written && a_.comp_.constants().is_type(*written) &&
        a_.comp_.constants().type_at(*written).get_kind() == types::type_kind::AUTO &&
        !a_.comp_.constants().type_at(*written).get_data().is<types::ctor_pattern>()) {
        return types::element_count::any();
    }
    auto& usize_type{a_.builtin(types::type_kind::USIZE)};
    // A length no one knows yet is the parameter's, whatever integer that is
    if (const auto given{a_.comptime_value(len)}) {
        const auto open{length_of(*given)};
        if (open && !open->known()) { return *open; }
    }
    // A cast that waits for its type is run now, not left to the running program
    const auto coerced{TRY([&] {
        const auto scope{a_.comptime_scope()};
        return a_.coerce_known(len, usize_type, src);
    }())};
    const auto length{length_of(TRY(a_.require_comptime(coerced, src)))};
    // A length an earlier error left without a value has none to give
    if (!length) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "An array's length must be a `usize` known at compile time");
    }

    return *length;
}

auto type_checks::length_of(ip::index value) const -> stdx::option<types::element_count> {
    const auto& pool{a_.comp_.constants()};
    if (a_.comp_.checking_bounds() && !pool.is_type(value)) {
        if (const auto unknown{pool.value_at(value).data.as_opt<ip::undefined_value>()}) {
            return types::element_count::unknown(unknown->name, unknown->id);
        }
    }
    const auto exact{int_of(pool, value)};
    const auto small{exact ? exact->to_u128() : stdx::none};
    if (!small || *small > static_cast<u128>(std::numeric_limits<usize>::max())) {
        return stdx::none;
    }
    return types::element_count{static_cast<usize>(*small)};
}

namespace {

// A vector in a C signature passes like `__m128` / `__m256` / `__m512`, which no other width has
[[nodiscard]] auto nonabi_vector(const types::type& t, u32 ptr_bits)
    -> stdx::option<const types::type&> {
    const auto scan{
        [ptr_bits](const types::type& inner) { return nonabi_vector(inner, ptr_bits); }};
    return t.get_data().visit(
        [&t, ptr_bits](types::vector vec) -> stdx::option<const types::type&> {
            const auto bits{types::vector_bits(vec, ptr_bits)};
            if (bits == 128 || bits == 256 || bits == 512) { return stdx::none; }
            return t;
        },
        [&scan](types::pointer p) { return scan(p.underlying); },
        [&scan](types::reference r) { return scan(r.underlying); },
        [&scan](types::slice sl) { return scan(sl.underlying); },
        [&scan](types::array ar) { return scan(ar.underlying); },
        [&scan](types::function fn) -> stdx::option<const types::type&> {
            for (const auto param : fn.params) {
                if (const auto found{scan(*param)}) { return found; }
            }
            return scan(fn.return_type);
        },
        [](const auto&) -> stdx::option<const types::type&> { return stdx::none; });
}

// The numbers an `extern` boundary can carry
constexpr std::string_view EXTERN_SCALARS{
    "extern signatures accept 8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on "
    "x86"};

// What an `extern` aggregate field's type holds that has no C ABI
struct abi_holdings {
    bool dyn{false};
    bool erased_fn{false};
    bool ghoti_fn{false}; // code called by ghoti's own convention
    bool reference{false};
};

auto scan_holdings(const types::type& t, abi_holdings& found) -> void {
    t.get_data().visit([&](const types::dyn_t&) { found.dyn = true; },
                       [&](const types::reference& r) {
                           found.reference = true;
                           scan_holdings(r.underlying, found);
                       },
                       [&](const types::pointer& p) { scan_holdings(p.underlying, found); },
                       [&](const types::slice& s) { scan_holdings(s.underlying, found); },
                       [&](const types::array& a) { scan_holdings(a.underlying, found); },
                       [&](const types::function& fn) {
                           const bool own{fn.conv == ast::calling_convention::AUTO};
                           found.erased_fn = found.erased_fn || fn.erased;
                           found.ghoti_fn  = found.ghoti_fn || (own && !fn.erased);
                           for (const auto param : fn.params) { scan_holdings(*param, found); }
                           scan_holdings(fn.return_type, found);
                       },
                       [](const auto&) {});
}

// A number C has no matching type for, here or inside what the type points at. Off x86, `f80`
// is software, and C has no 80-bit type to match
auto holds_nonabi_scalar(const types::type& t, bool native_f80) -> bool {
    if (const auto i{types::as_integer(t)}; i && t.get_kind() == types::type_kind::INT) {
        if (i->bits != 8 && i->bits != 16 && i->bits != 32 && i->bits != 64) { return true; }
    }
    if (t.get_kind() == types::type_kind::F80 && !native_f80) { return true; }
    if (t.get_kind() == types::type_kind::F16 || t.get_kind() == types::type_kind::F128) {
        return true;
    }

    const auto inner{
        [native_f80](const types::type& u) { return holds_nonabi_scalar(u, native_f80); }};
    return t.get_data().visit([&](const types::reference& r) { return inner(r.underlying); },
                              [&](const types::pointer& p) { return inner(p.underlying); },
                              [&](const types::slice& s) { return inner(s.underlying); },
                              [&](const types::array& a) { return inner(a.underlying); },
                              [&](const types::function& fn) {
                                  return std::ranges::any_of(
                                             fn.params,
                                             [&](const auto param) { return inner(*param); }) ||
                                         inner(fn.return_type);
                              },
                              [](const auto&) { return false; });
}

// What C passes in a way only a modeled ABI lowers: an aggregate, view or erased callable
auto passes_aggregate_by_value(const types::type& t) -> bool {
    if (types::is_generic_type(t)) { return false; }
    return t.get_data().visit(
        [](const types::struct_t& s) { return !s.is_bit_packed() && !s.fields.empty(); },
        [](const types::union_t& u) { return !u.is_bit_packed() && !u.fields.empty(); },
        [](const types::array& arr) { return arr.len != 0 || arr.null_terminated; },
        [](const types::slice&) { return true; },
        [](const types::closure_t&) { return true; },
        [](const types::function& fn) { return fn.erased; },
        [](const auto&) { return false; });
}

// The convention a ghoti one lowers to, as the code generator lowers it, for the C ABI model
[[nodiscard]] auto abi_conv_of(ast::calling_convention    conv,
                               const target::target_info& target) noexcept -> target::abi_conv {
    switch (conv) {
    case ast::calling_convention::AUTO:         return target::abi_conv::FAST;
    case ast::calling_convention::C:            return target::abi_conv::C;
    case ast::calling_convention::SYSV:         return target::abi_conv::X86_64_SYSV;
    case ast::calling_convention::WIN64:        return target::abi_conv::WIN64;
    case ast::calling_convention::X86_STDCALL:  return target::abi_conv::X86_STDCALL;
    case ast::calling_convention::X86_FASTCALL: return target::abi_conv::X86_FASTCALL;
    case ast::calling_convention::AAPCS:        return target::abi_conv::ARM_AAPCS;
    case ast::calling_convention::X86_WINAPI:
        return target.facts.arch == "x86" ? target::abi_conv::X86_STDCALL : target::abi_conv::C;
    }
    return target::abi_conv::C;
}

} // namespace

auto unmodeled_c_abi(const sema::context& ctx, const types::type& fn_type)
    -> stdx::option<std::string> {
    const auto fn{fn_type.get_data().as_opt<types::function>()};
    if (!fn || fn->conv == ast::calling_convention::AUTO) { return stdx::none; }
    const auto& target{ctx.target_info};
    if (target::c_abi_model_for(target, abi_conv_of(fn->conv, target)) !=
        target::c_abi_model::NONE) {
        return stdx::none;
    }

    stdx::option<const types::type&> offender;
    if (passes_aggregate_by_value(fn->return_type)) { offender = fn->return_type; }
    for (const auto param : fn->params) {
        if (!offender && passes_aggregate_by_value(*param)) { offender = *param; }
    }
    if (!offender) { return stdx::none; }
    return fmt::format("'{}' passes '{}' by value, but ghoti doesn't know how C passes aggregates "
                       "on '{}' yet; pass a pointer to it instead",
                       ctx.type_display_name(fn_type),
                       ctx.type_display_name(*offender),
                       target.triple);
}

auto type_checks::check_c_abi_model(const types::type& fn_type, const source& src) -> result<void> {
    const auto problem{unmodeled_c_abi(a_.comp_.ctx(), fn_type)};
    if (!problem) { return {}; }
    return a_.comp_.report(a_.u_, src, sema::error::UNSUPPORTED_TARGET, *problem);
}

auto type_checks::native_f80() const -> bool {
    const auto arch{a_.comp_.ctx().target_info.facts.arch};
    return arch == "x86_64" || arch == "x86";
}

auto type_checks::check_extern_scalars(const types::type& type, const source& src) -> result<void> {
    if (!holds_nonabi_scalar(type, native_f80())) { return {}; }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::ILLEGAL_REFERENCE_FIELD,
                           fmt::format("'{}' has no C ABI representation; {}",
                                       a_.comp_.ctx().type_display_name(type),
                                       EXTERN_SCALARS));
}

auto type_checks::check_extern_field(const types::type& type,
                                     std::string_view   kind,
                                     std::string_view   name,
                                     const source&      src) -> result<void> {
    abi_holdings found;
    scan_holdings(type, found);
    const auto refuse{[&](std::string message) -> result<void> {
        return a_.comp_.report(
            a_.u_, src, sema::error::ILLEGAL_REFERENCE_FIELD, std::move(message));
    }};
    if (found.dyn) {
        return refuse(fmt::format("extern {} field '{}' cannot involve `dyn` in any form; a `&dyn` "
                                  "/ `^dyn` fat pointer has no C ABI representation",
                                  kind,
                                  name));
    }
    if (found.erased_fn) {
        return refuse(
            fmt::format("extern {} field '{}' holds a `dyn Fn(...)`, a context beside its code, "
                        "which has no C ABI representation; use an `extern fn(...)`",
                        kind,
                        name));
    }
    if (found.ghoti_fn) {
        return refuse(
            fmt::format("extern {} field '{}' holds a `fn(...)`, whose calling convention is "
                        "ghoti's own; use an `extern fn(...)`, which C can call",
                        kind,
                        name));
    }
    if (found.reference) {
        return refuse(fmt::format("extern {} field '{}' cannot have a reference type; an 'extern' "
                                  "aggregate has no ABI representation for references, so use a "
                                  "pointer",
                                  kind,
                                  name));
    }
    if (holds_nonabi_scalar(type, native_f80())) {
        return refuse(fmt::format("extern {} field '{}' has type '{}', which has no C ABI "
                                  "representation; {}",
                                  kind,
                                  name,
                                  a_.comp_.ctx().type_display_name(type),
                                  EXTERN_SCALARS));
    }

    return check_extern_type(type, src);
}

auto type_checks::reject_type_holding(const types::type& type, const source& src) -> result<void> {
    // A `type` itself has its own message where it is bound
    if (type.get_kind() == types::type_kind::TYPE || !types::holds_type_values(type)) { return {}; }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::MUTABLE_TYPE_BINDING,
        fmt::format("a value of type '{}' holds 'type's and only exists at compile "
                    "time, so it cannot be stored in a 'let' or 'let mut' "
                    "binding; use 'const' instead",
                    a_.comp_.ctx().type_display_name(type)));
}

auto type_checks::reject_pattern(const types::type& type, const source& src) -> result<void> {
    // A `Ctor(auto)` pattern types what it's given, behind views or not
    for (stdx::option<const types::type&> at{type}; at;) {
        if (const auto pattern{at->get_data().as_opt<types::ctor_pattern>()}) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_AUTO_USAGE,
                fmt::format("'{}' only matches a value it's given, so it can type a parameter, "
                            "a return or an immutable binding, but not a field, a `let mut`, "
                            "or a view's elements",
                            pattern->display));
        }
        if (const auto arr{at->get_data().as_opt<types::array>()}) {
            at = arr->underlying;
        } else if (const auto s{at->get_data().as_opt<types::slice>()}) {
            at = s->underlying;
        } else {
            at = types::pointee_of(*at);
        }
    }
    return {};
}

auto type_checks::check_storable(const types::type& type, const source& src) -> result<void> {
    const auto& ctx{a_.comp_.ctx()};
    if (type.get_kind() == types::type_kind::INTERFACE) {
        const auto name{ctx.type_display_name(type)};
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::INTERFACE_NOT_A_VALUE,
            fmt::format("`{}` is an interface and cannot be stored by value; use "
                        "`&dyn {}`, `^dyn {}`, or an `impl {}` parameter",
                        name,
                        name,
                        name,
                        name));
    }

    if (type.get_kind() == types::type_kind::DYN) {
        const auto name{ctx.type_display_name(type)};
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_UNSIZED_TYPE,
            fmt::format("`{}` is unsized; use `&{}` or `^{}`", name, name, name));
    }

    TRY(reject_pattern(type, src));
    TRY(check_sized(type, "stored by value; use a pointer to it instead", src));

    // Only a parameter infers its elements' type from what it is given
    const auto element{[](const types::type& t) -> stdx::option<const types::type&> {
        if (const auto arr{t.get_data().as_opt<types::array>()}) { return arr->underlying; }
        if (const auto s{t.get_data().as_opt<types::slice>()}) { return s->underlying; }
        return stdx::none;
    }};
    for (auto elem{element(type)}; elem; elem = element(*elem)) {
        if (elem->get_kind() == types::type_kind::AUTO) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_AUTO_USAGE,
                "Array elements can only have type 'auto' in a function parameter");
        }
    }

    // `undefined`'s own type has no runtime representation, also as an array's elements
    const types::type* leaf{&type};
    while (const auto arr{leaf->get_data().as_opt<types::array>()}) { leaf = &arr->underlying; }
    if (leaf->get_kind() == types::type_kind::UNDEFINED) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPILE_TIME_ONLY_VALUE,
                               "'@TypeOf(undefined)' only exists at compile time; only a 'const' "
                               "binding can have this type");
    }

    return {};
}

auto type_checks::check_param(const types::type& type, const source& src) -> result<void> {
    // `[]auto` and `&Ctor(auto)` take their type from what each call gives
    for (stdx::option<const types::type&> at{type}; at;) {
        if (at->get_kind() == types::type_kind::AUTO || at->get_data().is<types::ctor_pattern>()) {
            return {};
        }
        if (const auto arr{at->get_data().as_opt<types::array>()}) {
            at = arr->underlying;
        } else if (const auto s{at->get_data().as_opt<types::slice>()}) {
            at = s->underlying;
        } else {
            at = types::pointee_of(*at);
        }
    }
    TRY(check_passable(type, src));
    return check_storable(type, src);
}

auto type_checks::check_return(const types::type& type, const source& src) -> result<void> {
    // A `Ctor(auto)` result is inferred like `auto`, then checked against the pattern
    if (type.get_data().is<types::ctor_pattern>()) { return {}; }
    TRY(check_passable(type, src));
    return check_storable(type, src);
}

auto type_checks::check_inhabited(const types::type& type, const source& src) -> result<void> {
    const types::type* leaf{&type};
    while (const auto arr{leaf->get_data().as_opt<types::array>()}) { leaf = &arr->underlying; }
    if (leaf->get_kind() != types::type_kind::NORETURN) { return {}; }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TYPE_MISMATCH,
                           "'noreturn' has no values, so nothing can be stored with this type");
}

auto type_checks::writes_reference(ref r) const -> bool {
    const auto inst{as_inst(r)};
    return inst && a_.mod().tag_of(*inst) == tag::ref_type;
}

auto type_checks::asked_for() const -> stdx::option<const instance_use&> {
    stdx::option<const instance_use&> found;
    stdx::option<const instance&>     body{a_.fn_};
    stdx::option<const nominal&>      scope{a_.scope_};
    // A signature being read for a call was asked for by that call
    if (a_.asked_at_) {
        found = *a_.asked_at_;
        body  = found->by;
        scope = found->within;
    }

    std::vector<gsl::not_null<const instance_use*>> seen;
    while (body || scope) {
        // A member of an instance type was asked for with the type, by whoever built it
        auto use{body && body->made_at ? stdx::option<const instance_use&>{*body->made_at}
                                       : stdx::option<const instance_use&>{}};
        for (auto type{body && body->scope ? stdx::option<const nominal&>{*body->scope} : scope};
             !use && type;
             type = type->enclosing) {
            if (type->creator && type->creator->made_at) { use = *type->creator->made_at; }
        }
        if (!use || std::ranges::contains(seen, gsl::not_null{use.raw()})) { break; }
        seen.emplace_back(use.raw());
        found = use;
        body  = use->by;
        scope = use->within;
    }
    return found;
}

auto type_checks::check_element(const types::type& type, ref written, const source& src)
    -> result<void> {
    if (type.get_kind() != types::type_kind::REFERENCE) { return {}; }
    constexpr std::string_view REFUSED{
        "an array or slice element cannot be a reference; use a raw pointer (`^T`)"};
    // A reference that arrived as a type argument is refused where that argument was given
    const auto asked{writes_reference(written) ? stdx::none : asked_for()};
    if (!asked) {
        return a_.comp_.report(
            a_.u_, src, sema::error::ILLEGAL_REFERENCE_FIELD, std::string{REFUSED});
    }
    return a_.comp_.report(
        *asked->u,
        asked->src,
        sema::error::ILLEGAL_REFERENCE_FIELD,
        std::string{REFUSED},
        a_.comp_.located_note(
            a_.u_,
            src,
            fmt::format("its element is a '{}' here", a_.comp_.ctx().type_display_name(type))));
}

auto type_checks::zero_is_value(const types::type& type) -> bool {
    // A type still being resolved is taken on trust
    if (const auto n{a_.comp_.nominal_of(type)}; n && n->state != nominal_state::RESOLVED) {
        return true;
    }

    const auto& data{type.get_data()};
    switch (type.get_kind()) {
    case types::type_kind::REFERENCE:
    case types::type_kind::SLICE:     return false;
    case types::type_kind::FUNCTION:  return type.is_generic_value();
    case types::type_kind::ARRAY:     {
        const auto arr{data.as_opt<types::array>()};
        return !arr || arr->len == 0 || zero_is_value(arr->underlying);
    }
    case types::type_kind::ENUM: {
        const auto en{data.as_opt<types::enum_t>()};
        const auto n{a_.comp_.nominal_of(type)};
        if (!en || en->non_exhaustive || !n) { return true; }
        return std::ranges::any_of(n->enum_values,
                                   [](const big_int& value) { return value.is_zero(); });
    }
    case types::type_kind::STRUCT: {
        const auto st{data.as_opt<types::struct_t>()};
        if (!st) { return true; }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { continue; }
            const auto valid{st->valid_of(i)};
            if (valid && !valid->holds(0)) { return false; }
            if (!zero_is_value(*st->fields[i])) { return false; }
        }
        return true;
    }
    case types::type_kind::UNION: {
        const auto un{data.as_opt<types::union_t>()};
        if (!un || un->is_untagged || un->is_bit_packed() || un->fields.empty()) { return true; }
        const auto layout{gir::union_layout_of(*un, a_.comp_.ctx().target_info.layout)};
        // All zero bytes are the first variant behind a tag, or whatever a niche's 0 stands for
        const auto filled{layout.tag.as_opt<gir::niche_filled>()};
        if (!filled) { return !un->fields.front() || zero_is_value(*un->fields.front()); }
        if (filled->at.valid.holds(0)) { return zero_is_value(*un->fields[filled->data_variant]); }
        const auto nth{(u128{0} - filled->at.valid.spare_at(0)) & filled->at.valid.mask()};
        return nth < un->fields.size() - 1;
    }
    default: return true;
    }
}

auto type_checks::check_sentinel_element(const types::type& type, const source& src)
    -> result<void> {
    if (type.get_data().is<types::ctor_pattern>() || zero_is_value(type)) { return {}; }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::TYPE_MISMATCH,
        fmt::format("A sentinel is an element of all zero bits, which is no value "
                    "of '{}'",
                    a_.comp_.ctx().type_display_name(type)));
}

auto type_checks::check_sized(const types::type& type, std::string_view use, const source& src)
    -> result<void> {
    if (type.get_kind() != types::type_kind::OPAQUE) { return {}; }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::ILLEGAL_OPAQUE_TYPE,
                           fmt::format("An 'opaque' value has no size, so it can't be {}", use));
}

auto type_checks::check_passable(const types::type& type, const source& src) -> result<void> {
    return check_sized(type, "passed or returned; use a pointer to it instead", src);
}

namespace {

auto holds_poly_in(const types::type& type, bool payloads, std::vector<const types::type*>& seen)
    -> bool {
    if (type.is_poly()) { return true; }
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        return holds_poly_in(arr->underlying, payloads, seen);
    }
    if (const auto slice{type.get_data().as_opt<types::slice>()}) {
        return holds_poly_in(slice->underlying, payloads, seen);
    }
    const auto any_field{[&](const auto& fields) {
        return std::ranges::any_of(fields, [&](stdx::option<types::type&> e) {
            return e && holds_poly_in(*e, payloads, seen);
        });
    }};
    if (const auto fields{types::structural_of(type)}) { return any_field(fields->fields); }
    if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && payloads) {
        if (std::ranges::contains(seen, &type)) { return false; }
        seen.emplace_back(&type);
        return any_field(ut->fields);
    }

    const auto inner{types::pointee_of(type)};
    return inner && holds_poly_in(*inner, payloads, seen);
}

} // namespace

auto holds_poly(const types::type& type) -> bool {
    std::vector<const types::type*> seen;
    return holds_poly_in(type, false, seen);
}

auto carries_poly(const types::type& type) -> bool {
    std::vector<const types::type*> seen;
    return holds_poly_in(type, true, seen);
}

auto type_checks::check_unpolymorphic(const types::type& type, const source& src) -> result<void> {
    if (!holds_poly(type)) { return {}; }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::ILLEGAL_POLY_MUTABILITY,
        "`mut?` takes its mutability from a function's `mut?` parameter, so only a "
        "function's parameters, result, and locals can use it");
}

auto type_checks::check_extern_type(const types::type& type, const source& src) -> result<void> {
    // What only exists at compile time has nothing to hand the other side of the boundary
    const auto comptime_only{[&] -> stdx::option<const types::type&> {
        const auto fn{type.get_data().as_opt<types::function>()};
        if (!fn) {
            return types::only_at_comptime(type) ? stdx::option<const types::type&>{type}
                                                 : stdx::none;
        }
        for (const auto param : fn->params) {
            if (types::only_at_comptime(*param)) {
                return stdx::option<const types::type&>{*param};
            }
        }
        if (types::only_at_comptime(fn->return_type)) {
            return stdx::option<const types::type&>{fn->return_type};
        }
        return stdx::none;
    }()};
    if (comptime_only) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' only exists at compile time, so it has no C ABI "
                                           "representation",
                                           a_.comp_.ctx().type_display_name(*comptime_only)));
    }

    if (const auto vec{nonabi_vector(type, a_.comp_.ptr_bits())}) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_EXTERN_VECTOR,
            fmt::format("'{}' has no C ABI; a vector crossing an `extern` boundary "
                        "must be 16, 32, or 64 bytes",
                        a_.comp_.ctx().type_display_name(*vec)));
    }

    return {};
}

auto type_checks::analyze_func(inst_id inst) -> result<operand> {
    if (!a_.declaring_ || !a_.is_comptime()) {
        // A literal in a runtime body is a function of its own, or the body of a closure after it
        if (a_.fn_ && !a_.declaring_) {
            if (callables{a_}.wrapping_closure(inst)) { return a_.void_value(); }
            return callables{a_}.local_function(inst, {});
        }

        // A literal a top-level statement holds is checked like a function nothing calls
        if (a_.statement_ && !a_.fn_) {
            const auto node{a_.src_of(inst).as_opt<ast::node_id>()};
            auto       member{a_.member_context_here()};
            member.symbol = a_.comp_.lasting_name(
                fmt::format("statement{}", node ? node->get_index() : std::to_underlying(inst)));
            auto declared{TRY(a_.comp_.declare_function(a_.u_, *a_.statement_, inst, member))};
            if (const auto fn{declared.as_opt<function_ref>()}) { a_.comp_.request_body(*fn->fn); }
            return declared;
        }

        // A bodyless signature is the type it spells wherever one is written, as in a field's type
        record_reader shape{a_.mod(), a_.mod().data_of(inst).pl.extra};
        shape.skip_body().skip_body().skip_body().skip_u32();
        constexpr auto SPELLS_TYPE{flags::BODYLESS | flags::TYPE_EXPR};
        if ((shape.u32_field() & SPELLS_TYPE) == SPELLS_TYPE && a_.typing_) {
            return comp::decls{a_.comp_}.function_type_of(a_.u_, inst, a_.member_context_here());
        }

        // A literal after the first in a module-level declaration is a function of its own
        if (!a_.declared_ || !a_.is_comptime()) {
            return a_.comp_.report(a_.u_,
                                   a_.src_of(inst),
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   "A function literal outside a function must be the value of a "
                                   "declaration");
        }
        return a_.declare_further_literal(inst, a_.member_context_here());
    }

    // A closure's own instruction declares it, with what it captures
    if (a_.closure_declares(inst)) { return a_.void_value(); }
    // Only the literal the declaration yields takes its name, one nested in its value is apart
    if (!declares_literal(a_.mod(), a_.mod().decl_at(*a_.declaring_), inst)) {
        a_.declared_ = a_.declaring_;
        return a_.declare_further_literal(inst, a_.member_context_here());
    }
    auto member{a_.member_context_here()};
    member.on_use = a_.on_use_;
    return a_.comp_.declare_function(a_.u_, a_.take_declaring(), inst, member);
}

} // namespace ghoti::sema::analysis
