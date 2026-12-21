#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <llvm/TargetParser/Triple.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/codegen/c_abi.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/layout.hh"
#include "compiler/gir/semantics.hh"
#include "compiler/ip/index.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/messages.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/type/numbers.hh"
#include "compiler/sema/type/vectors.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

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

auto intern_int(ip::pool& pool, const big_int& value, sema::type& type) -> ip::index {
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

auto analyzer::analyze_int_value(inst_id inst) -> result<operand> {
    const big_int value{static_cast<u128>(mod().data_of(inst).int_value)};
    return intern_int(comp_.constants(), value, builtin(sema::type_kind::COMPTIME_INT));
}

auto analyzer::negated_to_fit(inst_id inst, const big_int& value, const sema::type& type) const
    -> bool {
    const inst_id next{std::to_underlying(inst) + 1};
    if (std::to_underlying(next) >= mod().instruction_count() || mod().tag_of(next) != tag::neg) {
        return false;
    }

    return mod().data_of(next).un.operand == inst_ref(inst) &&
           sema::comptime_int_fits(-value, type, comp_.ptr_bits());
}

auto analyzer::analyze_int_lit(inst_id inst) -> result<operand> {
    auto          rec{record(inst)};
    const auto    limbs{rec.words_field()};
    const auto    width{rec.index_field()};
    const auto    bits{rec.u32_field()};
    const auto&   src{src_of(inst)};
    const big_int value{(bits & flags::INT_BIG) != 0 ? wide_limbs_value(limbs)
                                                     : big_int{limbs_value(limbs)}};
    const bool    is_signed{(bits & flags::INT_SIGNED) != 0};
    auto&         ctx{comp_.ctx()};
    const bool    sized{(bits & flags::INT_SIZE) != 0};

    // An unsuffixed character is an untyped integer that defaults to a code point's width
    if (!sized && !width) {
        auto& untyped{(bits & flags::INT_CHAR) != 0 ? ctx.get_char_constant()
                                                    : builtin(sema::type_kind::COMPTIME_INT)};
        return intern_int(comp_.constants(), value, untyped);
    }

    auto& type{sized ? builtin(is_signed ? sema::type_kind::ISIZE : sema::type_kind::USIZE)
                     : ctx.get_int(static_cast<u16>(*width), is_signed)};
    if (!sema::comptime_int_fits(value, type, comp_.ptr_bits()) &&
        !negated_to_fit(inst, value, type)) {
        return comp_.report(
            u_, src, sema::error::LITERAL_OUT_OF_RANGE, messages::literal_out_of_range(ctx, type));
    }

    return intern_int(comp_.constants(), value, type);
}

auto analyzer::analyze_float_lit(inst_id inst) -> result<operand> {
    auto       rec{record(inst)};
    const auto bits{f128::from_bits(limbs_value(rec.words_field()))};
    const auto suffix{
        rec.index_field().transform([](u32 f) { return static_cast<float_format>(f); })};

    // An untyped literal is kept in quad precision
    const auto node{src_of(inst).as_opt<ast::node_id>()};
    const auto lit{!suffix && node ? u_.source->ast.get_as_opt<ast::float_literal_expr>(*node)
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

    auto& type{[&] -> sema::type& {
        if (!suffix) { return builtin(sema::type_kind::COMPTIME_FLOAT); }
        switch (*suffix) {
        case float_format::HALF:   return builtin(sema::type_kind::F16);
        case float_format::SINGLE: return builtin(sema::type_kind::F32);
        case float_format::DOUBLE: return builtin(sema::type_kind::F64);
        case float_format::X87:    return builtin(sema::type_kind::F80);
        case float_format::QUAD:   return builtin(sema::type_kind::F128);
        }
        UNREACHABLE("Every float format names a type");
    }()};
    // A suffixed literal past its type's range is an infinity
    const auto index{gir::value::constant(comp_.constants(), bits, type).constant_index()};
    if (lit) {
        comp_.note_literal_digits(
            index, rounds_twice ? stdx::option<std::array<f128, 4>>{narrowed} : stdx::none);
    }
    return index;
}

auto analyzer::analyze_int_type(inst_id inst) -> result<operand> {
    auto       rec{record(inst)};
    const auto bits{rec.u32_field()};
    const auto is_signed{(rec.u32_field() & 1U) != 0};
    return interned_type(comp_.ctx().get_int(static_cast<u16>(bits), is_signed));
}

namespace {

// The mutability a container type's flags spell
[[nodiscard]] auto container_mutability(u32 bits) noexcept -> sema::types::mutability_modifiers {
    if ((bits & flags::POLY) != 0) { return sema::types::mut::POLY; }
    auto mut{(bits & flags::MUT) != 0 ? sema::types::mut::MUTABLE : sema::types::mut::CONSTANT};

    // `mut?` is the enclosing function's mutability, which each call supplies
    if ((bits & flags::POLY) != 0) { mut = sema::types::mut::POLY; }
    if ((bits & flags::VOLATILE) != 0) { mut = mut | sema::types::mut::VOLATILE; }
    return mut;
}

} // namespace

auto analyzer::analyze_elem_type(inst_id inst, tag t) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    auto&       elem{*TRY(resolve_type(*rec.ref_field(), src))};
    const auto  bits{rec.u32_field()};
    // `volatile T` is written like a pointer's modifier but names `T` itself, qualified
    if ((bits & flags::VOLATILE) != 0 && t == tag::ptr_type) {
        const auto name{comp_.ctx().type_display_name(elem)};
        const auto illegal{[&](std::string message) {
            return comp_.report(
                u_, src, sema::error::ILLEGAL_VOLATILE_QUALIFIER, std::move(message));
        }};
        if (sema::pointee_of(elem) || elem.get_kind() == sema::type_kind::SLICE) {
            return illegal(fmt::format("`volatile` can't qualify '{}' itself; to make what it "
                                       "reaches volatile, put `volatile` after its `^`, `&`, or "
                                       "`[]` (`^volatile T`)",
                                       name));
        }
        if (elem.get_kind() == sema::type_kind::ARRAY) {
            return illegal(fmt::format("`volatile` on an array qualifies its elements; write "
                                       "`[N]volatile T` instead of `volatile {}`",
                                       name));
        }
        if (elem.is_volatile()) { return illegal(fmt::format("'{}' is already volatile", name)); }
        return interned_type(*comp_.ctx().pool.with_volatile(elem, true));
    }

    if ((bits & flags::VOLATILE) != 0 && t == tag::ref_type) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_VOLATILE_QUALIFIER,
                            "A reference can't be volatile; read through a `^volatile T` instead");
    }

    // A `Ctor(auto)` element is checked where the whole type is used
    const bool pattern{elem.get_data().is<sema::types::ctor_pattern>()};

    // A slice's elements are stored by value, which a pointer or reference's pointee isn't
    if ((t == tag::slice_type && !pattern) || elem.get_kind() == sema::type_kind::INTERFACE) {
        TRY(check_storable(elem, src));
    }
    if (t == tag::slice_type && writes_reference(*record(inst).ref_field())) {
        TRY(check_element(elem, src));
    }

    auto&                         ctx{comp_.ctx()};
    const auto                    mut{container_mutability(bits)};
    stdx::option<sema::alignment> alignment;
    if (mod().tag_of(inst) == tag::ptr_type_aligned ||
        mod().tag_of(inst) == tag::slice_type_aligned) {
        auto aligned{record(inst)};
        aligned.skip_ref().skip_u32();
        alignment = TRY(alignment_of(*aligned.ref_field(), src));
    }

    // `&fn(...)` borrows the same callable that a bare `fn(...)` already is
    const auto elem_inst{as_inst(*record(inst).ref_field())};
    if (t == tag::ref_type && elem_inst && mod().tag_of(*elem_inst) == tag::fn_type) {
        return interned_type(elem);
    }

    if (t == tag::slice_type) { TRY(resolve_anonymous_element(elem, src)); }
    if (t == tag::slice_type && (bits & flags::SENTINEL) != 0) {
        TRY(check_sentinel_element(elem, src));
    }

    switch (t) {
    case tag::ptr_type: return interned_type(ctx.get_pointer(mut, elem, alignment));
    case tag::ref_type: return interned_type(ctx.get_reference(mut, elem));
    default:
        return interned_type(ctx.get_slice(mut, (bits & flags::SENTINEL) != 0, elem, alignment));
    }
}

auto analyzer::alignment_of(ref value_ref, const source& src) -> result<sema::alignment> {
    const auto value{TRY(resolve_value(value_ref, src))};
    const auto known{comptime_value(value)};
    return checked_alignment(known ? int_of(comp_.constants(), *known) : stdx::none, src);
}

auto analyzer::checked_alignment(stdx::option<big_int> number, const source& src)
    -> result<sema::alignment> {
    const auto small{number ? number->to_i128() : stdx::none};
    if (!small || *small <= 0 || *small > (i128{1} << 29) || (*small & (*small - 1)) != 0) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "An `align(n)` takes a power of two known at compile time");
    }
    return sema::make_alignment(static_cast<u64>(*small));
}

auto analyzer::analyze_fn_type(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  params{rec.refs_field()};
    const auto  names{rec.count()};
    for (u32 i{0}; i < names; ++i) { rec.skip_str(); }
    const auto ret{*rec.ref_field()};
    const auto conv{static_cast<ast::calling_convention>(rec.u32_field())};
    const auto bits{rec.u32_field()};
    const bool is_extern{(bits & flags::EXTERN_FN) != 0};
    // `dyn Fn(...)` is an erased `fn(...)` and an `impl Fn(...)` bound is a copmtime contract
    const bool is_pattern{(bits & flags::IMPL_FN) != 0};

    if (!is_extern && (bits & flags::EXPLICIT_CONV) != 0) {
        return comp_.report(u_,
                            src,
                            sema::error::CALLCONV_REQUIRES_EXTERN_FN,
                            "`callconv(...)` only applies to a thin `extern fn(...)` type; an "
                            "erased `fn(...)` callable has no C calling convention");
    }

    // Neither end of a function type may be inferred or have no size
    const auto check{[&](sema::type& type, const source& at, std::string_view end) -> result<void> {
        if (type.get_kind() == sema::type_kind::AUTO && !is_pattern) {
            return comp_.report(u_,
                                at,
                                sema::error::ILLEGAL_AUTO_USAGE,
                                fmt::format("Function types cannot have 'auto' {}", end));
        }

        return check_passable(type, at);
    }};

    auto& ctx{comp_.ctx()};
    auto  param_types{ctx.pool.get_many_unsafe(params.size())};
    for (usize i{0}; i < params.size(); ++i) {
        const auto& at{as_inst(params[i]) ? src_of(*as_inst(params[i])) : src};
        auto&       type{*TRY(resolve_type(params[i], at))};
        TRY(check(type, at, "parameter types"));
        param_types[i] = &type;
    }

    const auto& ret_src{as_inst(ret) ? src_of(*as_inst(ret)) : src};
    auto&       return_type{*TRY(resolve_type(ret, ret_src))};
    TRY(check(return_type, ret_src, "return type"));
    auto& fn_type{ctx.get_function(
        param_types, return_type, (bits & flags::VARIADIC) != 0, conv, !is_extern)};
    if (is_extern) { TRY(check_c_abi_model(fn_type, src)); }
    return interned_type(fn_type);
}

auto analyzer::analyze_tuple_type(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  refs{rec.refs_field()};
    const auto  bits{rec.u32_field()};
    const bool  spreads{(bits & flags::TUPLE_SPREAD) != 0};

    std::vector<gsl::not_null<sema::type*>> elements;
    for (usize i{0}; i < refs.size(); ++i) {
        const auto& at{as_inst(refs[i]) ? src_of(*as_inst(refs[i])) : src};
        if (!spreads || i + 1 != refs.size()) {
            elements.emplace_back(TRY(resolve_type(refs[i], at)));
            continue;
        }

        const auto value{TRY(resolve(refs[i], at))};
        const auto pack{value.as_opt<pack_ref>()};
        if (!pack) {
            return comp_.report(u_,
                                at,
                                sema::error::PACK_EXPANSION_MISPLACED,
                                "'...' in a tuple type may only expand a pack of types");
        }
        for (const auto& element : packs_[pack->index]) {
            elements.emplace_back(TRY(denoted_type(element, at)));
        }
    }

    return interned_type(*TRY(tuple_type(elements, (bits & flags::AGG_EXTERN) != 0, src)));
}

auto analyzer::structural_field(sema::type&      type,
                                std::string_view label,
                                bool             is_extern,
                                const source&    src) -> result<gsl::not_null<sema::type*>> {
    auto& field{*comp_.ctx().pool.value_type(type)};
    if (field.is_poison()) { return stdx::err{stop::POISON}; }
    if (field.get_kind() == sema::type_kind::AUTO) {
        return comp_.report(u_,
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

auto analyzer::tuple_type(gsl::span<const gsl::not_null<sema::type*>> elements,
                          bool                                        is_extern,
                          const source& src) -> result<gsl::not_null<sema::type*>> {
    std::vector<gsl::not_null<sema::type*>> held;
    for (usize i{0}; i < elements.size(); ++i) {
        held.emplace_back(TRY(
            structural_field(*elements[i], fmt::format("Tuple element {}", i), is_extern, src)));
    }
    return &comp_.ctx().get_tuple(held, is_extern);
}

auto analyzer::anonymous_struct_type(gsl::span<const std::string_view>           names,
                                     gsl::span<const gsl::not_null<sema::type*>> fields,
                                     const source& src) -> result<gsl::not_null<sema::type*>> {
    std::vector<gsl::not_null<sema::type*>> held;
    for (usize i{0}; i < fields.size(); ++i) {
        held.emplace_back(
            TRY(structural_field(*fields[i], fmt::format("Field '{}'", names[i]), false, src)));
    }
    return &comp_.ctx().get_anonymous_struct(names, held);
}

auto analyzer::holds_resolving(const sema::type& type) -> bool {
    const sema::type* held{&type};
    while (const auto arr{held->get_data().as_opt<sema::types::array>()}) {
        held = &arr->underlying;
    }
    if (const auto fields{sema::structural_of(*held)}) {
        return std::ranges::any_of(
            fields->fields, [&](stdx::option<sema::type&> e) { return holds_resolving(*e); });
    }
    const auto n{comp_.nominal_of(*held)};
    return n && n->state == nominal_state::FIELDS_RESOLVING;
}

auto analyzer::require_held_fields(sema::type& type, const source& src) -> result<void> {
    sema::type* held{&type};
    while (const auto arr{held->get_data().as_opt<sema::types::array>()}) {
        held = &arr->underlying;
    }
    if (const auto fields{sema::structural_of(*held)}) {
        for (const auto element : fields->fields) { TRY(require_held_fields(*element, src)); }
        return {};
    }

    // A type still resolving its own fields is sized once it has them
    const auto n{comp_.nominal_of(*held)};
    if (!n || n->state == nominal_state::FIELDS_RESOLVING) { return {}; }
    return comp_.require_fields(u_, src, *held);
}

auto analyzer::resolve_anonymous_element(sema::type& elem, const source& src) -> result<void> {
    // An element type written in the slice or array, as `[]struct { ... }`, has nothing else to
    // resolve it, though a field needs no layout of a slice's elements, which may still be
    // resolving, and resolves an array's elements itself
    if (comp_.resolving_fields()) { return {}; }
    sema::type* held{&elem};
    while (const auto arr{held->get_data().as_opt<sema::types::array>()}) {
        held = &arr->underlying;
    }
    const auto n{comp_.nominal_of(*held)};
    if (!n || n->state != nominal_state::DECLARED || !comp_.is_anonymous(*held)) { return {}; }
    return comp_.require_fields(u_, src, *held);
}

auto analyzer::analyze_array_type(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  len_ref{rec.ref_field()};
    const auto  elem_ref{*rec.ref_field()};
    auto&       elem{*TRY(resolve_type(elem_ref, src))};
    const auto  bits{rec.u32_field()};
    if (!len_ref) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "`[_]` takes its length from the items of an initializer it starts");
    }
    const auto len{TRY(array_length(*len_ref, src))};
    TRY(resolve_anonymous_element(elem, src));
    if (!elem.get_data().is<sema::types::ctor_pattern>()) {
        TRY(check_storable(elem, src));
        TRY(check_inhabited(elem, src));
    }
    if (writes_reference(elem_ref)) { TRY(check_element(elem, src)); }
    if ((bits & flags::SENTINEL) != 0) { TRY(check_sentinel_element(elem, src)); }

    // Past 2^48 bytes no target can address the array, and sizes start overflowing
    constexpr u128 MAX_ARRAY_BYTES{u128{1} << 48U};
    const bool     scalar{sema::is_numeric(elem.get_kind()) ||
                          elem.get_kind() == sema::type_kind::BOOL ||
                          elem.get_kind() == sema::type_kind::POINTER};
    const auto     elem_bytes{
        scalar
            ? gir::size_of(elem, codegen::type_layout::resolve(comp_.ctx().target_opts.triple_str))
            : usize{1}};
    if (u128{len} > MAX_ARRAY_BYTES || u128{len} * u128{elem_bytes} > MAX_ARRAY_BYTES) {
        return comp_.report(u_, src, sema::error::TYPE_MISMATCH, "Array type is too large");
    }

    return interned_type(comp_.ctx().get_array(
        container_mutability(bits), (bits & flags::SENTINEL) != 0, len, elem));
}

auto analyzer::array_length(ref len_ref, const source& src) -> result<usize> {
    const auto known{[&] -> result<operand> {
        const auto scope{comptime_scope()};
        return reevaluate(len_ref, src);
    }()};
    if (!known && known.error() == stop::RUNTIME) {
        return comp_.report_runtime_need(
            u_,
            stdx::none,
            sema::error::COMPTIME_EVALUATION_FAILED,
            "An array's length must be known at compile time; this one reads a runtime value");
    }

    const auto len{TRY(known)};
    auto&      usize_type{builtin(sema::type_kind::USIZE)};
    const auto coerced{TRY(coerce_to(len, usize_type, src, {.what = use_site::kind::STORE}))};
    const auto value{int_of(comp_.constants(), TRY(require_comptime(coerced, src)))};
    const auto small{value ? value->to_u128() : stdx::none};
    // A length an earlier error left without a value has none to give
    if (!small || *small > static_cast<u128>(std::numeric_limits<usize>::max())) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "An array's length must be a `usize` known at compile time");
    }

    return static_cast<usize>(*small);
}

namespace {

// A vector in a C signature passes like `__m128` / `__m256` / `__m512`, which no other width has
[[nodiscard]] auto nonabi_vector(const sema::type& t, u32 ptr_bits)
    -> stdx::option<const sema::type&> {
    const auto scan{[ptr_bits](const sema::type& inner) { return nonabi_vector(inner, ptr_bits); }};
    return t.get_data().visit(
        [&t, ptr_bits](sema::types::vector vec) -> stdx::option<const sema::type&> {
            const auto bits{sema::vector_bits(vec, ptr_bits)};
            if (bits == 128 || bits == 256 || bits == 512) { return stdx::none; }
            return t;
        },
        [&scan](sema::types::pointer p) { return scan(p.underlying); },
        [&scan](sema::types::reference r) { return scan(r.underlying); },
        [&scan](sema::types::slice sl) { return scan(sl.underlying); },
        [&scan](sema::types::array ar) { return scan(ar.underlying); },
        [&scan](sema::types::function fn) -> stdx::option<const sema::type&> {
            for (const auto param : fn.params) {
                if (const auto found{scan(*param)}) { return found; }
            }
            return scan(fn.return_type);
        },
        [](const auto&) -> stdx::option<const sema::type&> { return stdx::none; });
}

// The numbers an `extern` boundary can carry
constexpr std::string_view EXTERN_SCALARS{
    "extern signatures accept 8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on "
    "x86"};

// What an `extern` aggregate field's type holds that has no C ABI
struct abi_holdings {
    bool dyn{false};
    bool erased_fn{false};
    bool reference{false};
};

auto scan_holdings(const sema::type& t, abi_holdings& found) -> void {
    t.get_data().visit([&](const sema::types::dyn_t&) { found.dyn = true; },
                       [&](const sema::types::reference& r) {
                           found.reference = true;
                           scan_holdings(r.underlying, found);
                       },
                       [&](const sema::types::pointer& p) { scan_holdings(p.underlying, found); },
                       [&](const sema::types::slice& s) { scan_holdings(s.underlying, found); },
                       [&](const sema::types::array& a) { scan_holdings(a.underlying, found); },
                       [&](const sema::types::function& fn) {
                           if (fn.erased) { found.erased_fn = true; }
                           for (const auto param : fn.params) { scan_holdings(*param, found); }
                           scan_holdings(fn.return_type, found);
                       },
                       [](const auto&) {});
}

// A number C has no matching type for, here or inside what the type points at. Off x86, `f80`
// is software, and C has no 80-bit type to match
auto holds_nonabi_scalar(const sema::type& t, bool native_f80) -> bool {
    if (const auto i{sema::as_integer(t)}; i && t.get_kind() == sema::type_kind::INT) {
        if (i->bits != 8 && i->bits != 16 && i->bits != 32 && i->bits != 64) { return true; }
    }
    if (t.get_kind() == sema::type_kind::F80 && !native_f80) { return true; }
    if (t.get_kind() == sema::type_kind::F16 || t.get_kind() == sema::type_kind::F128) {
        return true;
    }

    const auto inner{
        [native_f80](const sema::type& u) { return holds_nonabi_scalar(u, native_f80); }};
    return t.get_data().visit([&](const sema::types::reference& r) { return inner(r.underlying); },
                              [&](const sema::types::pointer& p) { return inner(p.underlying); },
                              [&](const sema::types::slice& s) { return inner(s.underlying); },
                              [&](const sema::types::array& a) { return inner(a.underlying); },
                              [&](const sema::types::function& fn) {
                                  return std::ranges::any_of(
                                             fn.params,
                                             [&](const auto param) { return inner(*param); }) ||
                                         inner(fn.return_type);
                              },
                              [](const auto&) { return false; });
}

// What C passes in a way only a modeled ABI lowers: an aggregate, view or erased callable
auto passes_aggregate_by_value(const sema::type& t) -> bool {
    if (sema::is_generic_type(t)) { return false; }
    return t.get_data().visit(
        [](const sema::types::struct_t& s) { return !s.is_bit_packed() && !s.fields.empty(); },
        [](const sema::types::union_t& u) { return !u.is_bit_packed() && !u.fields.empty(); },
        [](const sema::types::array& arr) { return arr.len > 0 || arr.null_terminated; },
        [](const sema::types::slice&) { return true; },
        [](const sema::types::closure_t&) { return true; },
        [](const sema::types::function& fn) { return fn.erased; },
        [](const auto&) { return false; });
}

} // namespace

auto unmodeled_c_abi(const sema::context& ctx, const sema::type& fn_type)
    -> stdx::option<std::string> {
    const auto fn{fn_type.get_data().as_opt<sema::types::function>()};
    if (!fn || fn->conv == ast::calling_convention::AUTO) { return stdx::none; }
    const auto triple{codegen::resolve_target_triple(ctx.target_opts.triple_str)};
    if (codegen::has_c_abi_model(triple, codegen::to_llvm_callconv(fn->conv, triple))) {
        return stdx::none;
    }

    stdx::option<const sema::type&> offender;
    if (passes_aggregate_by_value(fn->return_type)) { offender = fn->return_type; }
    for (const auto param : fn->params) {
        if (!offender && passes_aggregate_by_value(*param)) { offender = *param; }
    }
    if (!offender) { return stdx::none; }
    return fmt::format("'{}' passes '{}' by value, but ghoti doesn't know how C passes aggregates "
                       "on '{}' yet; pass a pointer to it instead",
                       ctx.type_display_name(fn_type),
                       ctx.type_display_name(*offender),
                       triple.str());
}

auto analyzer::check_c_abi_model(const sema::type& fn_type, const source& src) -> result<void> {
    const auto problem{unmodeled_c_abi(comp_.ctx(), fn_type)};
    if (!problem) { return {}; }
    return comp_.report(u_, src, sema::error::UNSUPPORTED_TARGET, *problem);
}

auto analyzer::native_f80() const -> bool {
    const auto arch{codegen::target_facts::resolve(comp_.ctx().target_opts.triple_str).arch};
    return arch == "x86_64" || arch == "x86";
}

auto analyzer::check_extern_scalars(const sema::type& type, const source& src) -> result<void> {
    if (!holds_nonabi_scalar(type, native_f80())) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ILLEGAL_REFERENCE_FIELD,
                        fmt::format("'{}' has no C ABI representation; {}",
                                    comp_.ctx().type_display_name(type),
                                    EXTERN_SCALARS));
}

auto analyzer::check_extern_field(const sema::type& type,
                                  std::string_view  kind,
                                  std::string_view  name,
                                  const source&     src) -> result<void> {
    abi_holdings found;
    scan_holdings(type, found);
    const auto refuse{[&](std::string message) -> result<void> {
        return comp_.report(u_, src, sema::error::ILLEGAL_REFERENCE_FIELD, std::move(message));
    }};
    if (found.dyn) {
        return refuse(fmt::format("extern {} field '{}' cannot involve `dyn` in any form; a `&dyn` "
                                  "/ `^dyn` fat pointer has no C ABI representation",
                                  kind,
                                  name));
    }
    if (found.erased_fn) {
        return refuse(
            fmt::format("extern {} field '{}' holds an erased `fn(...)` callable, which has "
                        "no C ABI representation; use a thin `extern fn(...)`",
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
                                  comp_.ctx().type_display_name(type),
                                  EXTERN_SCALARS));
    }

    return check_extern_type(type, src);
}

auto analyzer::reject_type_holding(const sema::type& type, const source& src) -> result<void> {
    // A `type` itself has its own message where it is bound
    if (type.get_kind() == sema::type_kind::TYPE || !sema::holds_type_values(type)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::MUTABLE_TYPE_BINDING,
                        fmt::format("a value of type '{}' holds 'type's and only exists at compile "
                                    "time, so it cannot be stored in a 'let' or 'let mut' "
                                    "binding; use 'const' instead",
                                    comp_.ctx().type_display_name(type)));
}

auto analyzer::reject_pattern(const sema::type& type, const source& src) -> result<void> {
    // A `Ctor(auto)` pattern types what it's given, behind views or not
    for (stdx::option<const sema::type&> at{type}; at;) {
        if (const auto pattern{at->get_data().as_opt<sema::types::ctor_pattern>()}) {
            return comp_.report(
                u_,
                src,
                sema::error::ILLEGAL_AUTO_USAGE,
                fmt::format("'{}' only matches a value it's given, so it can type a parameter, "
                            "a return or an immutable binding, but not a field, a `let mut`, "
                            "or a view's elements",
                            pattern->display));
        }
        if (const auto arr{at->get_data().as_opt<sema::types::array>()}) {
            at = arr->underlying;
        } else if (const auto s{at->get_data().as_opt<sema::types::slice>()}) {
            at = s->underlying;
        } else {
            at = sema::pointee_of(*at);
        }
    }
    return {};
}

auto analyzer::check_storable(const sema::type& type, const source& src) -> result<void> {
    auto& ctx{comp_.ctx()};
    if (type.get_kind() == sema::type_kind::INTERFACE) {
        const auto name{ctx.type_display_name(type)};
        return comp_.report(u_,
                            src,
                            sema::error::INTERFACE_NOT_A_VALUE,
                            fmt::format("`{}` is an interface and cannot be stored by value; use "
                                        "`&dyn {}`, `^dyn {}`, or an `impl {}` parameter",
                                        name,
                                        name,
                                        name,
                                        name));
    }

    if (type.get_kind() == sema::type_kind::DYN) {
        const auto name{ctx.type_display_name(type)};
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_UNSIZED_TYPE,
                            fmt::format("`{}` is unsized; use `&{}` or `^{}`", name, name, name));
    }

    TRY(reject_pattern(type, src));
    TRY(check_sized(type, "stored by value; use a pointer to it instead", src));

    // Only a parameter infers its elements' type from what it is given
    const auto element{[](const sema::type& t) -> stdx::option<const sema::type&> {
        if (const auto arr{t.get_data().as_opt<sema::types::array>()}) { return arr->underlying; }
        if (const auto s{t.get_data().as_opt<sema::types::slice>()}) { return s->underlying; }
        return stdx::none;
    }};
    for (auto elem{element(type)}; elem; elem = element(*elem)) {
        if (elem->get_kind() == sema::type_kind::AUTO) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_AUTO_USAGE,
                                "Array elements can only have type 'auto' in a function parameter");
        }
    }

    // `undefined`'s own type has no runtime representation, also as an array's elements
    const sema::type* leaf{&type};
    while (const auto arr{leaf->get_data().as_opt<sema::types::array>()}) {
        leaf = &arr->underlying;
    }
    if (leaf->get_kind() == sema::type_kind::UNDEFINED) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPILE_TIME_ONLY_VALUE,
                            "'@TypeOf(undefined)' only exists at compile time; only a 'const' "
                            "binding can have this type");
    }

    return {};
}

auto analyzer::check_inhabited(const sema::type& type, const source& src) -> result<void> {
    const sema::type* leaf{&type};
    while (const auto arr{leaf->get_data().as_opt<sema::types::array>()}) {
        leaf = &arr->underlying;
    }
    if (leaf->get_kind() != sema::type_kind::NORETURN) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        "'noreturn' has no values, so nothing can be stored with this type");
}

auto analyzer::writes_reference(ref r) const -> bool {
    const auto inst{as_inst(r)};
    return inst && mod().tag_of(*inst) == tag::ref_type;
}

auto analyzer::check_element(const sema::type& type, const source& src) -> result<void> {
    if (type.get_kind() != sema::type_kind::REFERENCE) { return {}; }
    return comp_.report(
        u_,
        src,
        sema::error::ILLEGAL_REFERENCE_FIELD,
        "an array or slice element cannot be a reference; use a raw pointer (`^T`)");
}

auto analyzer::zero_is_value(const sema::type& type) -> bool {
    // A type still being resolved is taken on trust
    if (const auto n{comp_.nominal_of(type)}; n && n->state != nominal_state::RESOLVED) {
        return true;
    }

    const auto& data{type.get_data()};
    switch (type.get_kind()) {
    case sema::type_kind::REFERENCE:
    case sema::type_kind::SLICE:     return false;
    case sema::type_kind::FUNCTION:  return type.is_generic_value();
    case sema::type_kind::ARRAY:     {
        const auto arr{data.as_opt<sema::types::array>()};
        return !arr || arr->len == 0 || zero_is_value(arr->underlying);
    }
    case sema::type_kind::ENUM: {
        const auto en{data.as_opt<sema::types::enum_t>()};
        const auto n{comp_.nominal_of(type)};
        if (!en || en->non_exhaustive || !n) { return true; }
        return std::ranges::any_of(n->enum_values,
                                   [](const big_int& value) { return value.is_zero(); });
    }
    case sema::type_kind::STRUCT: {
        const auto st{data.as_opt<sema::types::struct_t>()};
        if (!st) { return true; }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { continue; }
            const auto valid{st->valid_of(i)};
            if (valid && !valid->holds(0)) { return false; }
            if (!zero_is_value(*st->fields[i])) { return false; }
        }
        return true;
    }
    case sema::type_kind::UNION: {
        const auto un{data.as_opt<sema::types::union_t>()};
        if (!un || un->is_untagged || un->is_bit_packed() || un->fields.empty()) { return true; }
        const auto layout{gir::union_layout_of(
            *un, codegen::type_layout::resolve(comp_.ctx().target_opts.triple_str))};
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

auto analyzer::check_sentinel_element(const sema::type& type, const source& src) -> result<void> {
    if (type.get_data().is<sema::types::ctor_pattern>() || zero_is_value(type)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        fmt::format("A sentinel is an element of all zero bits, which is no value "
                                    "of '{}'",
                                    comp_.ctx().type_display_name(type)));
}

auto analyzer::check_sized(const sema::type& type, std::string_view use, const source& src)
    -> result<void> {
    if (type.get_kind() != sema::type_kind::OPAQUE) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ILLEGAL_OPAQUE_TYPE,
                        fmt::format("An 'opaque' value has no size, so it can't be {}", use));
}

auto analyzer::check_passable(const sema::type& type, const source& src) -> result<void> {
    return check_sized(type, "passed or returned; use a pointer to it instead", src);
}

namespace {

auto holds_poly_in(const sema::type& type, bool payloads, std::vector<const sema::type*>& seen)
    -> bool {
    if (type.is_poly()) { return true; }
    if (const auto arr{type.get_data().as_opt<sema::types::array>()}) {
        return holds_poly_in(arr->underlying, payloads, seen);
    }
    if (const auto slice{type.get_data().as_opt<sema::types::slice>()}) {
        return holds_poly_in(slice->underlying, payloads, seen);
    }
    const auto any_field{[&](const auto& fields) {
        return std::ranges::any_of(fields, [&](stdx::option<sema::type&> e) {
            return e && holds_poly_in(*e, payloads, seen);
        });
    }};
    if (const auto fields{sema::structural_of(type)}) { return any_field(fields->fields); }
    if (const auto ut{type.get_data().as_opt<sema::types::union_t>()}; ut && payloads) {
        if (std::ranges::contains(seen, &type)) { return false; }
        seen.emplace_back(&type);
        return any_field(ut->fields);
    }

    const auto inner{sema::pointee_of(type)};
    return inner && holds_poly_in(*inner, payloads, seen);
}

} // namespace

auto holds_poly(const sema::type& type) -> bool {
    std::vector<const sema::type*> seen;
    return holds_poly_in(type, false, seen);
}

auto carries_poly(const sema::type& type) -> bool {
    std::vector<const sema::type*> seen;
    return holds_poly_in(type, true, seen);
}

auto analyzer::check_unpolymorphic(const sema::type& type, const source& src) -> result<void> {
    if (!holds_poly(type)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ILLEGAL_POLY_MUTABILITY,
                        "`mut?` takes its mutability from a function's `mut?` parameter, so only a "
                        "function's parameters, result, and locals can use it");
}

auto analyzer::check_extern_type(const sema::type& type, const source& src) -> result<void> {
    // What only exists at compile time has nothing to hand the other side of the boundary
    const auto comptime_only{[&] -> stdx::option<const sema::type&> {
        const auto fn{type.get_data().as_opt<sema::types::function>()};
        if (!fn) {
            return sema::only_at_comptime(type) ? stdx::option<const sema::type&>{type}
                                                : stdx::none;
        }
        for (const auto param : fn->params) {
            if (sema::only_at_comptime(*param)) { return stdx::option<const sema::type&>{*param}; }
        }
        if (sema::only_at_comptime(fn->return_type)) {
            return stdx::option<const sema::type&>{fn->return_type};
        }
        return stdx::none;
    }()};
    if (comptime_only) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' only exists at compile time, so it has no C ABI "
                                        "representation",
                                        comp_.ctx().type_display_name(*comptime_only)));
    }

    if (const auto vec{nonabi_vector(type, comp_.ptr_bits())}) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_EXTERN_VECTOR,
                            fmt::format("'{}' has no C ABI; a vector crossing an `extern` boundary "
                                        "must be 16, 32, or 64 bytes",
                                        comp_.ctx().type_display_name(*vec)));
    }

    return {};
}

auto analyzer::analyze_func(inst_id inst) -> result<operand> {
    if (!declaring_ || !is_comptime()) {
        // A literal in a runtime body is a function of its own, or the body of a closure after it
        if (fn_ && !declaring_) {
            if (wrapping_closure(inst)) { return void_value(); }
            return local_function(inst, {});
        }

        // A literal a top-level statement holds is checked like a function nothing calls
        if (statement_ && !fn_) {
            const auto node{src_of(inst).as_opt<ast::node_id>()};
            auto       member{member_context_here()};
            member.symbol = comp_.lasting_name(
                fmt::format("statement{}", node ? node->get_index() : std::to_underlying(inst)));
            const auto declared{TRY(comp_.declare_function(u_, *statement_, inst, member))};
            if (const auto fn{declared.as_opt<function_ref>()}) { comp_.request_body(*fn->fn); }
            return declared;
        }

        // A bodyless signature is the type it spells wherever one is written, as in a field's type
        record_reader shape{mod(), mod().data_of(inst).pl.extra};
        shape.skip_body().skip_body().skip_body().skip_u32();
        constexpr auto SPELLS_TYPE{flags::BODYLESS | flags::TYPE_EXPR};
        if ((shape.u32_field() & SPELLS_TYPE) == SPELLS_TYPE && typing_) {
            return comp_.function_type_of(u_, inst, member_context_here());
        }

        // A literal after the first in a module-level declaration is a function of its own
        if (!declared_ || !is_comptime()) {
            return comp_.report(u_,
                                src_of(inst),
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                "A function literal outside a function must be the value of a "
                                "declaration");
        }
        return declare_further_literal(inst, member_context_here());
    }

    // A closure's own instruction declares it, with what it captures
    if (closure_declares(inst)) { return void_value(); }
    // Only the literal the declaration yields takes its name, one nested in its value is apart
    if (!declares_literal(mod(), mod().decl_at(*declaring_), inst)) {
        declared_ = declaring_;
        return declare_further_literal(inst, member_context_here());
    }
    auto member{member_context_here()};
    member.on_use = on_use_;
    return comp_.declare_function(u_, take_declaring(), inst, member);
}

} // namespace ghoti::sema::analysis
