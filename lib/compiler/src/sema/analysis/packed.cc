#include <algorithm>
#include <string_view>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/conversions.hh"
#include "compiler/sema/type/numbers.hh"
#include "compiler/sema/type/vectors.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

namespace {

using gir::instruction_kind;

// A vector's lanes have no settled bit order inside a packed aggregate
[[nodiscard]] auto packed_vector_hint(const sema::type& field) -> std::string_view {
    if (!sema::is_vector(field)) { return ""; }
    return " (store a vector's lanes as `[N]T` instead)";
}

// `bool` is `i1` and a packed aggregate its own `iN`, so their bits are reinterpreted
[[nodiscard]] auto reinterprets_bits(sema::type_kind kind) -> bool {
    return sema::is_float(kind) || kind == sema::type_kind::BOOL ||
           kind == sema::type_kind::STRUCT || kind == sema::type_kind::UNION;
}

[[nodiscard]] auto is_address(sema::type_kind kind) -> bool {
    return kind == sema::type_kind::POINTER || kind == sema::type_kind::REFERENCE;
}

} // namespace

auto analyzer::check_packed_field(sema::type&      field,
                                  std::string_view name,
                                  std::string_view kind,
                                  const source&    src) -> result<void> {
    if (sema::packed_field_bits(field, comp_.ptr_bits())) { return {}; }
    return comp_.report(
        u_,
        src,
        sema::error::ILLEGAL_PACKED_FIELD,
        fmt::format("field '{}' of type '{}' cannot appear in a 'packed {}'; only integers, "
                    "floats, 'bool', enums, pointers, packed aggregates, and fixed arrays of "
                    "those are allowed{}",
                    name,
                    comp_.ctx().type_display_name(field),
                    kind,
                    packed_vector_hint(field)));
}

auto analyzer::reject_packed_alignment(std::string_view name,
                                       std::string_view kind,
                                       const source&    src) -> result<void> {
    return comp_.report(
        u_,
        src,
        sema::error::ILLEGAL_PACKED_FIELD,
        fmt::format("a 'packed {}' field cannot specify 'align' (field '{}')", kind, name));
}

auto analyzer::check_packed_width(u64 bits, std::string_view kind, const source& src)
    -> result<void> {
    if (bits >= 1 && bits <= sema::MAX_INT_BITS) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ILLEGAL_PACKED_FIELD,
                        fmt::format("a 'packed {}' backing width of {} bits is unsupported; "
                                    "the backing integer must be 1..{} bits wide",
                                    kind,
                                    bits,
                                    sema::MAX_INT_BITS));
}

auto analyzer::declared_backing(gsl::span<const inst_id> body,
                                u64                      bits,
                                std::string_view         kind,
                                const source&            src) -> result<stdx::option<sema::type&>> {
    if (body.empty()) { return stdx::none; }
    const auto& backing_src{src_of(body.back())};
    auto&       backing{*TRY(eval_type(body, backing_src))};
    const auto  display{comp_.ctx().type_display_name(backing)};
    if (backing.get_kind() != sema::type_kind::INT) {
        return comp_.report(u_,
                            backing_src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("a 'packed {}' backing type must be a fixed-width integer "
                                        "like 'u8' or 'i16'; found '{}'",
                                        kind,
                                        display));
    }

    if (const auto width{sema::int_width(backing)}; width != bits) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("a 'packed {}' with backing type '{}' must fill {} bits, "
                                        "but its fields {} {} bits",
                                        kind,
                                        display,
                                        width,
                                        kind == "struct" ? "fill" : "are at most",
                                        bits));
    }

    return backing;
}

auto analyzer::backing_int(u32 bits) -> sema::type& {
    return comp_.ctx().get_int(static_cast<u16>(bits), false);
}

void analyzer::zero_backing(const place& whole, u32 bits) {
    auto& backing_type{backing_int(bits)};
    builder_
        .emit_store(gir::value{whole.address.data, backing_type},
                    constant(comp_.constants().intern(u64{0}, backing_type), backing_type))
        .is_initializer = true;
}

auto analyzer::materialize_packed(const ip::value& value, sema::type& type, const source& src)
    -> result<gir::value> {
    const auto  ptr_bits{comp_.ptr_bits()};
    const auto  st{type.get_data().as_opt<sema::types::struct_t>()};
    const auto  slot{builder_.emit_alloca(type)};
    const place whole{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = true};
    const auto  n{
        st ? sema::packed_backing_bits(*st, ptr_bits).value_or(1)
           : sema::packed_union_backing_bits(type.get_data().as<sema::types::union_t>(), ptr_bits)
                 .value_or(1)};
    zero_backing(whole, n);

    // Each field clears its bits in the backing, then sets the ones its known value has
    auto&      backing_type{backing_int(n)};
    const auto merge_known{[&](usize index, ip::index field) -> result<void> {
        auto&         field_type{field_type_at(type, index)};
        const auto    at{packed_layout(type, index, field_type)};
        auto&         pool{comp_.constants()};
        const big_int ones{i128{-1}};
        const auto    all_ones{wrap_int(ones, at.n, false)};
        const auto    mask{wrap_int(ones, at.fbits, false).shl(at.offset) & all_ones};
        const auto    bits{
            wrap_int(TRY(bits_of(field, field_type, src)), at.fbits, false).shl(at.offset)};
        const gir::value old{builder_.emit_load(whole.address, backing_type), backing_type};
        const gir::value cleared{
            builder_.emit_binary(
                instruction_kind::AND,
                old,
                constant(intern_int(pool, all_ones ^ mask, backing_type), backing_type),
                backing_type),
            backing_type};
        const gir::value merged{
            builder_.emit_binary(instruction_kind::OR,
                                 cleared,
                                 constant(intern_int(pool, bits, backing_type), backing_type),
                                 backing_type),
            backing_type};
        builder_.emit_store(whole.address, merged);
        return {};
    }};

    if (const auto agg{value.data.as_opt<ip::aggregate_value>()}) {
        for (usize i{0}; i < agg->elements.size(); ++i) {
            if (agg->elements[i]) { TRY(merge_known(i, *agg->elements[i])); }
        }
    } else if (const auto un{value.data.as_opt<ip::union_value>()}; un && !un->payload.empty()) {
        const auto& ut{type.get_data().as<sema::types::union_t>()};
        const auto  field{std::ranges::find(ut.field_names, un->active_field)};
        TRY(merge_known(static_cast<usize>(field - ut.field_names.begin()), un->payload.front()));
    }

    return load(place{.address = whole.address, .pointee = &type, .is_mutable = false});
}

auto analyzer::field_type_at(sema::type& type, usize index) -> sema::type& {
    if (const auto st{type.get_data().as_opt<sema::types::struct_t>()}) {
        return st->type_at(index);
    }
    return type.get_data().as<sema::types::union_t>().type_at(index);
}

auto analyzer::packed_layout(sema::type& type, usize index, sema::type& field) -> packed_bits {
    const auto  ptr_bits{comp_.ptr_bits()};
    packed_bits at{.n = 1, .offset = 0, .fbits = 1};
    if (const auto st{type.get_data().as_opt<sema::types::struct_t>()}) {
        at.n      = sema::packed_backing_bits(*st, ptr_bits).value_or(1);
        at.offset = sema::packed_field_offset(*st, index, ptr_bits);
    } else {
        at.n = sema::packed_union_backing_bits(type.get_data().as<sema::types::union_t>(), ptr_bits)
                   .value_or(1);
    }

    at.fbits = sema::packed_field_bits(field, ptr_bits).value_or(at.n);
    return at;
}

auto analyzer::packed_place(const place& base, usize index, sema::type& field) -> place {
    auto at{packed_layout(*base.pointee, index, field)};
    if (base.packed) {
        at.parent = static_cast<u32>(packed_parents_.size());
        packed_parents_.emplace_back(base);
    }

    return place{
        .address    = base.address,
        .pointee    = &field,
        .is_mutable = base.is_mutable,
        .packed     = at,
        .poly       = base.poly,
        .indirect   = base.indirect,
    };
}

auto analyzer::packed_extract(const gir::value& object,
                              sema::type&       type,
                              usize             index,
                              sema::type&       field) -> gir::value {
    const auto at{packed_layout(type, index, field)};
    return bits_extract(gir::value{object.data, backing_int(at.n)}, at, field);
}

auto analyzer::packed_read(const place& p) -> gir::value {
    const auto& at{*p.packed};
    auto&       backing_type{backing_int(at.n)};
    if (at.parent) {
        const auto parent{packed_parents_[*at.parent]};
        return bits_extract(gir::value{packed_read(parent).data, backing_type}, at, *p.pointee);
    }

    const gir::value backing{builder_.emit_load(p.address, backing_type), backing_type};
    return bits_extract(backing, at, *p.pointee);
}

void analyzer::packed_store(const place& p, const gir::value& value) {
    const auto& at{*p.packed};
    auto&       backing_type{backing_int(at.n)};

    // A field of a packed field merges into that field's bits, which are then written in turn
    if (at.parent) {
        const auto       parent{packed_parents_[*at.parent]};
        const gir::value old{packed_read(parent).data, backing_type};
        packed_store(parent, bits_merge(old, at, *p.pointee, value));
        return;
    }

    const gir::value old{builder_.emit_load(p.address, backing_type), backing_type};
    builder_.emit_store(p.address, bits_merge(old, at, *p.pointee, value));
}

auto analyzer::bits_extract(const gir::value& backing, const packed_bits& at, sema::type& field)
    -> gir::value {
    auto&            backing_type{backing_int(at.n)};
    const gir::value shifted{
        at.offset == 0 ? backing
                       : gir::value{builder_.emit_binary(instruction_kind::SHR,
                                                         backing,
                                                         constant(comp_.constants().intern(
                                                                      u64{at.offset}, backing_type),
                                                                  backing_type),
                                                         backing_type),
                                    backing_type}};

    const auto kind{field.get_kind()};
    if (kind == sema::type_kind::INT) {
        const auto cast{sema::int_width(field) < at.n ? instruction_kind::TRUNC_CAST
                                                      : instruction_kind::WIDEN_CAST};
        return gir::value{builder_.emit_cast(cast, shifted, field), field};
    }

    auto&      narrow{backing_int(at.fbits)};
    const auto cast{at.fbits < at.n ? instruction_kind::TRUNC_CAST : instruction_kind::WIDEN_CAST};
    const gir::value narrowed{builder_.emit_cast(cast, shifted, narrow), narrow};
    if (reinterprets_bits(kind)) {
        return gir::value{builder_.emit_cast(instruction_kind::BIT_CAST, narrowed, field), field};
    }

    if (is_address(kind)) {
        return gir::value{builder_.emit_cast(instruction_kind::PTR_FROM_INT, narrowed, field),
                          field};
    }

    // An enum or `usize` is the field-width integer reinterpreted
    if (sema::is_same_unqualified(narrow, field)) { return narrowed; }
    return gir::value{builder_.emit_cast(instruction_kind::BIT_CAST, narrowed, field), field};
}

auto analyzer::bits_merge(const gir::value&  old,
                          const packed_bits& at,
                          sema::type&        field,
                          const gir::value&  value) -> gir::value {
    auto& backing_type{backing_int(at.n)};
    auto& narrow{backing_int(at.fbits)};

    const auto kind{field.get_kind()};
    gir::value as_bits{value};
    if (reinterprets_bits(kind)) {
        as_bits = gir::value{builder_.emit_cast(instruction_kind::BIT_CAST, value, narrow), narrow};
    } else if (is_address(kind)) {
        as_bits =
            gir::value{builder_.emit_cast(instruction_kind::INT_FROM_PTR, value, narrow), narrow};
    } else {
        const auto value_bits{
            value.type ? sema::packed_field_bits(*value.type, comp_.ptr_bits()).value_or(at.fbits)
                       : at.fbits};
        if (at.fbits < value_bits) {
            as_bits =
                gir::value{builder_.emit_cast(instruction_kind::TRUNC_CAST, value, narrow), narrow};
        } else if (at.fbits > value_bits) {
            as_bits =
                gir::value{builder_.emit_cast(instruction_kind::WIDEN_CAST, value, narrow), narrow};
        } else if (value.type && !sema::is_same_unqualified(*value.type, narrow)) {
            as_bits =
                gir::value{builder_.emit_cast(instruction_kind::BIT_CAST, value, narrow), narrow};
        }
    }

    auto&            pool{comp_.constants()};
    const auto       int_constant{[&](const big_int& v) {
        return constant(intern_int(pool, v, backing_type), backing_type);
    }};
    const gir::value widened{
        builder_.emit_cast(instruction_kind::WIDEN_CAST, as_bits, backing_type), backing_type};
    const gir::value shifted{
        at.offset == 0
            ? widened
            : gir::value{builder_.emit_binary(
                             instruction_kind::SHL,
                             widened,
                             constant(pool.intern(u64{at.offset}, backing_type), backing_type),
                             backing_type),
                         backing_type}};

    const big_int ones{i128{-1}};
    const auto    all_ones{wrap_int(ones, at.n, false)};
    const auto    mask{wrap_int(ones, at.fbits, false).shl(at.offset) & all_ones};

    const gir::value bits_in{
        builder_.emit_binary(instruction_kind::AND, shifted, int_constant(mask), backing_type),
        backing_type};
    const gir::value cleared{
        builder_.emit_binary(
            instruction_kind::AND, old, int_constant(all_ones ^ mask), backing_type),
        backing_type};
    return gir::value{builder_.emit_binary(instruction_kind::OR, cleared, bits_in, backing_type),
                      backing_type};
}

} // namespace ghoti::sema::analysis
