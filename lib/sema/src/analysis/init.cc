#include "init.hh"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "attributes.hh"
#include "drops.hh"
#include "gir/instruction.hh"
#include "index.hh"
#include "module/sema/error.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "support/string_utils.hh"
#include "tuples.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/callables.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "vectors.hh"

namespace ghoti::sema::analysis {

namespace {

// The fewest elements an array of numbers has before it is read from a global
constexpr usize HOISTED_ARRAY_MIN{16};

// Whether every element of `agg`, an array of integers, floats or bools, is a known number
[[nodiscard]] auto is_plain_number_array(const ip::pool&            pool,
                                         const ip::aggregate_value& agg,
                                         const types::type&         type) -> bool {
    const auto& arr{type.get_data().as<types::array>()};
    const auto  kind{arr.underlying.get_kind()};
    if (arr.null_terminated || types::is_vector(arr.underlying) ||
        (!types::is_integer(kind) && !types::is_float(kind) && kind != types::type_kind::BOOL)) {
        return false;
    }
    return std::ranges::all_of(agg.elements, [&](const stdx::option<ip::index>& e) {
        if (!e || pool.is_type(*e)) { return false; }
        const auto& data{pool.value_at(*e).data};
        return data.is<i64>() || data.is<u64>() || data.is<i128>() || data.is<u128>() ||
               data.is<big_int>() || data.is<f128>() || data.is<bool>();
    });
}

// One `.name = value` entry of a struct initializer
struct named_value {
    std::string_view name;
    ref              value;
};

[[nodiscard]] auto named_values(record_reader& rec) -> std::vector<named_value> {
    std::vector<named_value> out;
    const auto               count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto name{rec.str_field()};
        out.emplace_back<named_value>({.name = name, .value = *rec.ref_field()});
    }

    return out;
}

} // namespace

auto initializers::analyze_init_struct(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  type_ref{rec.ref_field()};
    if (!type_ref) { return anon_init{inst}; }
    return init_as(inst, *TRY(a_.resolve_type(*type_ref, src)), src);
}

auto initializers::analyze_init_array(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  type_ref{rec.ref_field()};
    if (!type_ref) { return anon_init{inst}; }
    return init_as(inst, *TRY(a_.resolve_type(*type_ref, src)), src);
}

auto initializers::analyze_array_lit(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  len_ref{rec.ref_field()};
    auto&       elem{*TRY(a_.resolve_type(*rec.ref_field(), src))};
    const auto  bits{rec.u32_field()};
    const auto  items{rec.refs_field()};
    if ((bits & flags::POLY) != 0) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_POLY_MUTABILITY,
                               "An array literal's elements have a mutability of their own, so its "
                               "type can't be `mut?`; write `mut` or leave it out");
    }
    const auto len{len_ref ? TRY(type_checks{a_}.array_length(*len_ref, src))
                           : types::element_count{items.size()}};
    TRY(type_checks{a_}.resolve_anonymous_element(elem, src));
    const auto mut{(bits & flags::MUT) != 0 ? types::mut::MUTABLE : types::mut::CONSTANT};
    auto&      type{a_.comp_.ctx().get_array(mut, (bits & flags::SENTINEL) != 0, len, elem)};
    return init_as(inst, type, src);
}

auto initializers::init_as(inst_id inst, types::type& type, const source& src) -> result<operand> {
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    switch (type.get_kind()) {
    case types::type_kind::STRUCT:
        if (types::is_tuple(type)) { return init_tuple(inst, type, src); }
        if (a_.mod().tag_of(inst) != tag::init_struct) { break; }
        return init_struct(inst, type, src);
    case types::type_kind::UNION:
        if (a_.mod().tag_of(inst) != tag::init_struct) { break; }
        return init_union(inst, type, src);
    case types::type_kind::ARRAY: return init_array(inst, type, src);
    default:                      break;
    }

    // An enum has no members to set, and other types have no initializer list at all
    if (type.get_kind() == types::type_kind::ENUM) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ARITY_MISMATCH,
                               "Enums cannot be initialized with an initializer expression as they "
                               "lack member variables");
    }
    // A vector's lanes are listed like an array's elements
    if (const auto vec{types::vector_of(type)}; vec && a_.mod().tag_of(inst) != tag::init_struct) {
        auto& lanes{
            a_.comp_.ctx().get_array(types::mut::CONSTANT, false, vec->len, vec->underlying)};
        const auto built{TRY(init_array(inst, lanes, src))};
        return a_.coerce_to(built, type, src, {.what = use_site::kind::STORE});
    }

    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TYPE_MISMATCH,
                           fmt::format("Only struct and union types may be used in initializer "
                                       "expressions; found '{}'",
                                       a_.comp_.ctx().type_display_name(type)));
}

auto initializers::init_struct(inst_id inst, types::type& type, const source& src)
    -> result<operand> {
    auto rec{a_.record(inst)};
    rec.skip_ref();
    const auto  entries{named_values(rec)};
    const auto& st{type.get_data().as<types::struct_t>()};

    // Every field is named once, exists, and is given or has a default
    ankerl::unordered_dense::set<std::string_view> seen;
    std::vector<std::string_view>                  duplicates;
    std::vector<std::string_view>                  unknown;
    std::vector<usize>                             indices;
    for (const auto& entry : entries) {
        if (!seen.insert(entry.name).second) { duplicates.emplace_back(entry.name); }
        const auto found{std::ranges::find(st.field_names, entry.name)};
        if (found == st.field_names.end()) {
            unknown.emplace_back(entry.name);
        } else {
            indices.emplace_back(static_cast<usize>(found - st.field_names.begin()));
            attributes{a_}.warn_deprecated_field(type, indices.back(), src);
            lsp_index{a_}.note_init_field(inst, entry.name, type, indices.back());
        }
    }

    for (const auto at : indices) {
        if (a_.may_use_field(st, at)) { continue; }
        auto hidden{a_.private_field_error(type, st, at)};
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_PRIVATE_ACCESS,
                               std::move(hidden.message),
                               stdx::none,
                               std::move(hidden.fixes));
    }

    if (!duplicates.empty()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::DUPLICATE_FIELD,
                               fmt::format("Struct initializer contains duplicate field{}: {}",
                                           string_utils::plural_suffix(duplicates.size()),
                                           fmt::join(duplicates, ", ")));
    }

    const auto                    defaults{TRY(field_defaults(type))};
    std::vector<std::string_view> missing;
    for (usize i{0}; i < st.field_names.size(); ++i) {
        if (!seen.contains(st.field_names[i]) && !defaults[i].present()) {
            missing.emplace_back(st.field_names[i]);
        }
    }

    if (!missing.empty()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::MISSING_FIELD,
                               fmt::format("Struct initializer missing required field{}: {}",
                                           string_utils::plural_suffix(missing.size()),
                                           fmt::join(missing, ", ")));
    }

    if (!unknown.empty()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNKNOWN_FIELD,
                               fmt::format("Struct initializer contains unknown field{}: {}",
                                           string_utils::plural_suffix(unknown.size()),
                                           fmt::join(unknown, ", ")));
    }

    const auto field_value{[&](usize index, ref value_ref) -> result<operand> {
        const auto value{TRY(a_.resolve_value(value_ref, src))};
        const auto stored{
            TRY(a_.coerce_to(value, st.type_at(index), src, {.what = use_site::kind::STORE}))};
        TRY(drops{a_}.check_lent_closure(value_ref, st.type_at(index), src));
        return a_.checked_field(type, index, stored, src);
    }};

    if (a_.is_comptime()) {
        std::vector<stdx::option<ip::index>> elements(st.fields.size());
        for (usize i{0}; i < entries.size(); ++i) {
            const auto value{TRY(field_value(indices[i], entries[i].value))};
            elements[indices[i]] = TRY(a_.require_comptime(value, src));
        }

        for (usize i{0}; i < st.fields.size(); ++i) {
            if (elements[i] || !defaults[i].present()) { continue; }
            const auto value{TRY(field_default(type, i, defaults[i], src))};
            elements[i] = TRY(a_.require_comptime(value, src));
        }

        return a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type);
    }

    const auto slot{a_.builder_.emit_alloca(type)};

    // A bit-packed struct starts as a zeroed backing integer that each field's bits are merged into
    if (st.is_bit_packed()) {
        const place whole{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = true};
        packed{a_}.zero_backing(whole,
                                types::packed_backing_bits(st, a_.comp_.ptr_bits()).value_or(1));
        for (usize i{0}; i < entries.size(); ++i) {
            const auto given{TRY(field_value(indices[i], entries[i].value))};
            packed{a_}.packed_store(
                packed{a_}.packed_place(whole, indices[i], st.type_at(indices[i])),
                TRY(a_.as_runtime(given, src)));
        }

        for (usize i{0}; i < st.fields.size(); ++i) {
            if (seen.contains(st.field_names[i]) || !defaults[i].present()) { continue; }
            const auto given{TRY(field_default(type, i, defaults[i], src))};
            packed{a_}.packed_store(packed{a_}.packed_place(whole, i, st.type_at(i)),
                                    TRY(a_.as_runtime(given, src)));
        }

        return a_.load(place{.address = whole.address, .pointee = &type, .is_mutable = false});
    }

    for (usize i{0}; i < entries.size(); ++i) {
        auto& field_type{st.type_at(indices[i])};

        // A `type` field holds no runtime value
        if (field_type.get_kind() == types::type_kind::TYPE) { continue; }
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, type}, {a_.usize_constant(indices[i])}, field_type)};
        const auto coerced{TRY(field_value(indices[i], entries[i].value))};
        const auto value{TRY(a_.as_runtime(coerced, src))};
        a_.builder_.emit_store(gir::value{at, field_type}, value).is_initializer = true;
    }

    for (usize i{0}; i < st.fields.size(); ++i) {
        if (seen.contains(st.field_names[i]) || !defaults[i].present()) { continue; }
        auto&      field_type{st.type_at(i)};
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, type}, {a_.usize_constant(i)}, field_type)};
        const auto coerced{TRY(field_default(type, i, defaults[i], src))};
        const auto value{TRY(a_.as_runtime(coerced, src))};
        a_.builder_.emit_store(gir::value{at, field_type}, value).is_initializer = true;
    }

    return gir::value{a_.builder_.emit_load(gir::value{slot, type}, type), type};
}

auto initializers::positional_values(inst_id inst) -> stdx::option<gsl::span<const ref>> {
    auto rec{a_.record(inst)};
    switch (a_.mod().tag_of(inst)) {
    case tag::init_array: rec.skip_ref(); return rec.refs_field();
    // `.{}` names no fields, so it lists no values either
    case tag::init_struct:
        rec.skip_ref();
        if (named_values(rec).empty()) { return gsl::span<const ref>{}; }
        return stdx::none;
    default: return stdx::none;
    }
}

auto initializers::init_tuple(inst_id inst, types::type& type, const source& src)
    -> result<operand> {
    const auto refs{positional_values(inst)};
    if (!refs) {
        return a_.comp_.report(
            a_.u_, src, sema::error::TYPE_MISMATCH, "A tuple is initialized by position");
    }

    const auto values{TRY(positional_operands(inst, src))};
    const auto count{type.get_data().as<types::struct_t>().fields.size()};
    if (values.size() != count) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ARITY_MISMATCH,
                               fmt::format("Expected {} tuple element{}, found {}",
                                           count,
                                           string_utils::plural_suffix(count),
                                           values.size()));
    }

    return build_fields(type, values, src);
}

auto initializers::positional_operands(inst_id inst, const source& src)
    -> result<std::vector<operand>> {
    std::vector<operand> values;
    if (a_.mod().tag_of(inst) != tag::init_array) { return values; }
    auto rec{a_.record(inst)};
    rec.skip_ref();
    const auto refs{rec.refs_field()};
    const auto mask{rec.words_field()};
    for (usize i{0}; i < refs.size(); ++i) {
        if ((mask[i / 32] & (1U << (i % 32))) == 0) {
            values.emplace_back(TRY(a_.resolve_value(refs[i], src)));
            continue;
        }
        auto spread{TRY(spread_values(refs[i], src))};
        std::ranges::move(spread, std::back_inserter(values));
    }
    return values;
}

auto initializers::spread_values(ref spread_ref, const source& src)
    -> result<std::vector<operand>> {
    const auto value{TRY(a_.resolve_value(spread_ref, src))};
    if (const auto pack{value.as_opt<pack_ref>()}) { return drops{a_}.take_pack(*pack); }

    const auto tuple{tuples{a_}.indexed_tuple(value)};
    if (!tuple) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::PACK_EXPANSION_MISPLACED,
                               "'...' may only expand a parameter pack or a tuple");
    }
    std::vector<operand> values;
    for (const auto name : tuple->field_names) {
        values.emplace_back(TRY(a_.field_value(spread_ref, name, src)));
    }
    return values;
}

auto initializers::pack_tuple_type(pack_ref pack, const source& src)
    -> result<gsl::not_null<types::type*>> {
    std::vector<gsl::not_null<types::type*>> types;
    for (const auto& value : a_.packs_[pack.index]) {
        types.emplace_back(&a_.pack_element_type(value));
    }
    return type_checks{a_}.tuple_type(types, false, src);
}

auto initializers::pack_tuple(pack_ref pack, const source& src) -> result<operand> {
    auto& type{*TRY(pack_tuple_type(pack, src))};
    return build_fields(type, TRY(drops{a_}.take_pack(pack)), src);
}

auto initializers::build_fields(types::type&             type,
                                gsl::span<const operand> values,
                                const source&            src) -> result<operand> {
    const auto& st{type.get_data().as<types::struct_t>()};
    const auto  element{[&](usize i) -> result<operand> {
        const auto stored{
            TRY(a_.coerce_to(values[i], st.type_at(i), src, {.what = use_site::kind::STORE}))};
        return a_.checked_field(type, i, stored, src);
    }};

    // A tuple holding a type has no runtime form
    if (a_.is_comptime() || types::only_at_comptime(type)) {
        std::vector<stdx::option<ip::index>> elements;
        for (usize i{0}; i < values.size(); ++i) {
            elements.emplace_back(TRY(a_.require_comptime(TRY(element(i)), src)));
        }
        return a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type);
    }

    const auto slot{a_.builder_.emit_alloca(type)};
    for (usize i{0}; i < values.size(); ++i) {
        auto&      field_type{st.type_at(i)};
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, type}, {a_.usize_constant(i)}, field_type)};
        const auto value{TRY(a_.as_runtime(TRY(element(i)), src))};
        a_.builder_.emit_store(gir::value{at, field_type}, value).is_initializer = true;
    }

    return gir::value{a_.builder_.emit_load(gir::value{slot, type}, type), type};
}

auto initializers::literal_parts_of(inst_id inst, const source& src) -> result<literal_parts> {
    literal_parts parts;
    if (positional_values(inst)) {
        parts.values = TRY(positional_operands(inst, src));
    } else {
        // Each field is named once, and a literal that names one names them all
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (const auto& entry : named_values(rec)) {
            if (entry.name.empty()) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::TYPE_MISMATCH,
                    "An untyped `.{ ... }` lists its values by position or names "
                    "every one, not both");
            }
            if (std::ranges::contains(parts.names, entry.name)) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::DUPLICATE_FIELD,
                                       fmt::format("Field '{}' is named twice", entry.name));
            }
            parts.names.emplace_back(entry.name);
            parts.values.emplace_back(TRY(a_.resolve_value(entry.value, src)));
        }
    }

    for (auto& value : parts.values) {
        if (a_.is_untyped_literal(value) || value.is<merge_ref>() || value.is<pack_ref>()) {
            value = TRY(a_.concrete(value, src));
        }
    }
    return parts;
}

auto initializers::literal_type(const literal_parts& parts, const source& src)
    -> result<gsl::not_null<types::type*>> {
    std::vector<gsl::not_null<types::type*>> types;
    types.reserve(parts.values.size());
    for (const auto& value : parts.values) { types.emplace_back(&a_.pack_element_type(value)); }
    if (parts.names.empty()) { return type_checks{a_}.tuple_type(types, false, src); }
    return type_checks{a_}.anonymous_struct_type(parts.names, types, src);
}

auto initializers::literal_type(inst_id inst, const source& src)
    -> result<gsl::not_null<types::type*>> {
    return literal_type(TRY(literal_parts_of(inst, src)), src);
}

auto initializers::aggregate_literal(inst_id inst, const source& src) -> result<operand> {
    const auto parts{TRY(literal_parts_of(inst, src))};
    auto&      type{*TRY(literal_type(parts, src))};
    operand    built{TRY(build_fields(type, parts.values, src))};
    lsp_index{a_}.note_type(inst, built);
    return built;
}

auto initializers::analyze_with_init(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    auto        base{TRY(a_.resolve_value(*rec.ref_field(), src))};
    // A reference's struct is copied
    if (a_.type_of(base).get_kind() == types::type_kind::REFERENCE) {
        base = TRY(a_.read_through_reference(base, src));
    }
    auto& type{a_.type_of(base)};
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    const auto st{type.get_data().as_opt<types::struct_t>()};
    if (!st) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`with` copies a struct with fields replaced, but '{}' is {}",
                        a_.comp_.ctx().type_display_name(type),
                        type.get_kind() == types::type_kind::UNION
                            ? "a union; assign it a new value to change its active field"
                            : "not a struct"));
    }

    // Each field is replaced once, exists, and may be written here
    const auto                                     entries{named_values(rec)};
    ankerl::unordered_dense::set<std::string_view> seen;
    std::vector<usize>                             indices;
    for (const auto& entry : entries) {
        if (!seen.insert(entry.name).second) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::DUPLICATE_FIELD,
                                   fmt::format("Field '{}' is replaced twice", entry.name));
        }
        const auto found{std::ranges::find(st->field_names, entry.name)};
        if (found == st->field_names.end()) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::UNKNOWN_FIELD,
                                   fmt::format("'{}' has no field '{}'",
                                               a_.comp_.ctx().type_display_name(type),
                                               entry.name));
        }
        indices.emplace_back(static_cast<usize>(found - st->field_names.begin()));
        attributes{a_}.warn_deprecated_field(type, indices.back(), src);
        lsp_index{a_}.note_init_field(inst, entry.name, type, indices.back());
    }
    for (const auto at : indices) {
        if (a_.may_use_field(*st, at)) { continue; }
        auto hidden{a_.private_field_error(type, *st, at)};
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_PRIVATE_ACCESS,
                               std::move(hidden.message),
                               stdx::none,
                               std::move(hidden.fixes));
    }

    const auto replacement{[&](usize i) -> result<operand> {
        const auto value{TRY(a_.resolve_value(entries[i].value, src))};
        const auto stored{TRY(
            a_.coerce_to(value, st->type_at(indices[i]), src, {.what = use_site::kind::STORE}))};
        return a_.checked_field(type, indices[i], stored, src);
    }};

    // Known values fold into a new aggregate of the base's fields and the replacements
    if (a_.is_comptime()) {
        const auto                           whole{TRY(a_.require_comptime(base, src))};
        std::vector<stdx::option<ip::index>> elements(st->fields.size());
        for (usize i{0}; i < entries.size(); ++i) {
            elements[indices[i]] = TRY(a_.require_comptime(TRY(replacement(i)), src));
        }
        for (const auto at : indices) {
            const auto old{TRY(a_.comptime_field(whole, st->field_names[at], src))};
            TRY(drops{a_}.let_go_of(TRY(a_.require_comptime(old, src)), st->type_at(at), src));
        }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (elements[i]) { continue; }
            const auto kept{TRY(a_.comptime_field(whole, st->field_names[i], src))};
            elements[i] = TRY(a_.require_comptime(kept, src));
        }
        return a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type);
    }

    // A copy of the base, then each replacement stored over its field
    const auto slot{a_.builder_.emit_alloca(type)};
    a_.builder_.emit_store(gir::value{slot, type}, TRY(a_.as_runtime(base, src))).is_initializer =
        true;
    if (st->is_bit_packed()) {
        const place whole{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = true};
        for (usize i{0}; i < entries.size(); ++i) {
            const auto given{TRY(replacement(i))};
            packed{a_}.packed_store(
                packed{a_}.packed_place(whole, indices[i], st->type_at(indices[i])),
                TRY(a_.as_runtime(given, src)));
        }
        return a_.load(place{.address = whole.address, .pointee = &type, .is_mutable = false});
    }
    for (usize i{0}; i < entries.size(); ++i) {
        auto& field_type{st->type_at(indices[i])};
        if (field_type.get_kind() == types::type_kind::TYPE) { continue; }
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, type}, {a_.usize_constant(indices[i])}, field_type)};
        const auto value{TRY(a_.as_runtime(TRY(replacement(i)), src))};
        TRY(drops{a_}.let_go_of(place{.address    = gir::value{at, field_type},
                                      .pointee    = &field_type,
                                      .is_mutable = true},
                                src));
        a_.builder_.emit_store(gir::value{at, field_type}, value);
    }
    return gir::value{a_.builder_.emit_load(gir::value{slot, type}, type), type};
}

auto initializers::field_defaults(types::type& type) -> result<std::vector<default_source>> {
    // A tuple's elements and an anonymous struct's fields have no defaults
    if (const auto fields{types::structural_of(type)}) {
        return std::vector<default_source>(fields->fields.size());
    }
    const auto n{a_.comp_.nominal_of(type)};
    ASSERT(n, "Sema declares every nominal type it reaches");

    // A built type's defaults are the values its descriptor gave
    if (n->synthesized) {
        const auto                  st{type.get_data().as_opt<types::struct_t>()};
        std::vector<default_source> out(st ? st->fields.size() : 0);
        for (usize i{0}; i < out.size() && i < n->synthetic_defaults.size(); ++i) {
            out[i].known = n->synthetic_defaults[i];
        }
        return out;
    }

    const auto&   m{*n->owner->uir};
    record_reader rec{m, m.data_of(n->inst).pl.extra};
    rec.skip_u32().skip_body();
    const auto captures{rec.count()};
    for (u32 i{0}; i < captures; ++i) { rec.skip_ref().skip_u32().skip_str(); }

    std::vector<default_source> defaults;
    const auto                  count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        rec.skip_str().skip_u32().skip_body();
        defaults.emplace_back(default_source{.body = rec.body_field()});
        rec.skip_body();
    }

    return defaults;
}

auto initializers::field_default(types::type&          type,
                                 usize                 index,
                                 const default_source& from,
                                 const source&         src) -> result<operand> {
    const auto value{TRY(evaluate_field_default(type, index, from, src))};
    if (const auto known{a_.comptime_value(value)}) {
        a_.comp_.note_field_default(type, index, *known);
    }
    return a_.checked_field(type, index, value, src);
}

auto initializers::evaluate_field_default(types::type&          type,
                                          usize                 index,
                                          const default_source& from,
                                          const source&         src) -> result<operand> {
    const auto  n{a_.comp_.nominal_of(type)};
    const auto& st{type.get_data().as<types::struct_t>()};
    if (from.known) {
        return a_.coerce_to(*from.known, st.type_at(index), src, {.what = use_site::kind::STORE});
    }

    const auto body{from.body};

    // A default reads the values its type captured, so one with any is analyzed in the type's scope
    const bool foreign{n->owner->index != a_.u_.index};
    const bool captured{!n->captures.empty()};

    // A default declared in another module runs here, analyzed in that module's scope
    if ((foreign || captured) && a_.gir_fn_ && a_.fn_ && !a_.is_comptime()) {
        analyzer owner{a_.comp_, *n->owner, *a_.fn_, *a_.gir_fn_};
        owner.enter(*n);
        owner.builder_.set_insert_point(*a_.gir_fn_, *a_.builder_.get_segment());
        owner.builder_.set_location(a_.builder_.get_location());
        owner.builder_.set_splice(a_.builder_.is_splicing());
        const auto out{TRY(owner.analyze_body(body))};
        ASSERT(out.yielded && !owner.jump_, "AstGen rejects a field default that jumps");

        // Coerced where the default is written, since `src` is in this module's AST
        const auto& at{owner.src_of(body.back())};
        const auto  typed{TRY(
            owner.coerce_to(*out.yielded, st.type_at(index), at, {.what = use_site::kind::STORE}))};
        const auto  known{owner.comptime_value(typed)};
        auto        value{known ? operand{*known} : operand{TRY(owner.as_runtime(typed, at))}};
        // This function carries on where the default's code ended
        a_.builder_.set_segment(*owner.builder_.get_segment());
        return value;
    }

    // A default declared in another module is evaluated there, at compile time
    if (foreign || captured) {
        analyzer owner{a_.comp_, *n->owner};
        owner.enter(*n);
        const auto out{TRY(owner.analyze_body(body))};
        ASSERT(out.yielded && !owner.jump_, "AstGen rejects a field default that jumps");

        // Coerced where the default is written, since `src` is in this module's AST
        const auto& at{owner.src_of(body.back())};
        const auto  typed{TRY(
            owner.coerce_to(*out.yielded, st.type_at(index), at, {.what = use_site::kind::STORE}))};
        const auto  known{owner.comptime_value(typed)};
        if (!known) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   foreign ? "A field default declared in another module must "
                                             "be known at compile time"
                                           : "A field default that reads a compile-time parameter "
                                             "must be known at compile time here");
        }

        return operand{*known};
    }

    const auto out{TRY(a_.analyze_body(body))};
    ASSERT(out.yielded && !a_.jump_, "AstGen rejects a field default that jumps");
    return a_.coerce_to(*out.yielded, st.type_at(index), src, {.what = use_site::kind::STORE});
}

auto initializers::init_union(inst_id inst, types::type& type, const source& src)
    -> result<operand> {
    auto rec{a_.record(inst)};
    rec.skip_ref();
    const auto entries{named_values(rec)};
    if (entries.size() != 1) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "A union initializer must set exactly one field");
    }

    // Looked up at initializer, as `src` may be the target decl (recorded as the field)
    const auto index{TRY(a_.field_index(type, entries.front().name, a_.src_of(inst)))};
    lsp_index{a_}.note_init_field(inst, entries.front().name, type, index);
    const auto given{TRY(a_.resolve_value(entries.front().value, src))};
    return union_of(type, index, given, src);
}

auto initializers::union_of(types::type& type, usize index, const operand& given, const source& src)
    -> result<operand> {
    const auto& ut{type.get_data().as<types::union_t>()};
    auto&       field_type{ut.type_at(index)};
    const auto  value{TRY(a_.coerce_to(given, field_type, src, {.what = use_site::kind::STORE}))};
    // A union holding a type or an untyped number has no runtime form
    if (a_.is_comptime() || types::only_at_comptime(type)) {
        const auto payload{TRY(a_.require_comptime(value, src))};
        return a_.comp_.constants().intern(
            ip::union_value{.active_field = std::string{ut.field_names[index]},
                            .payload      = {payload}},
            type);
    }

    const auto slot{a_.builder_.emit_alloca(type)};
    if (ut.is_bit_packed()) {
        const place whole{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = true};
        packed{a_}.zero_backing(
            whole, types::packed_union_backing_bits(ut, a_.comp_.ptr_bits()).value_or(1));
        packed{a_}.packed_store(packed{a_}.packed_place(whole, index, field_type),
                                TRY(a_.as_runtime(value, src)));
        return a_.load(place{.address = whole.address, .pointee = &type, .is_mutable = false});
    }

    if (ut.is_untagged) {
        a_.builder_.emit_store(gir::value{slot, field_type}, TRY(a_.as_runtime(value, src)));
        return gir::value{a_.builder_.emit_load(gir::value{slot, type}, type), type};
    }

    a_.builder_.emit_set_union_tag(gir::value{slot, type}, static_cast<u32>(index));
    a_.builder_
        .emit_store(a_.union_payload(gir::value{slot, type}, index, field_type),
                    TRY(a_.as_runtime(value, src)))
        .is_initializer = true;
    return gir::value{a_.builder_.emit_load(gir::value{slot, type}, type), type};
}

auto initializers::init_array(inst_id inst, types::type& type, const source& src)
    -> result<operand> {
    // `T{ a, b }` and `.{ a, b }` list their values, `[N]T{ a, b }` its items
    const bool array_lit{a_.mod().tag_of(inst) == tag::array_lit};
    if (!array_lit && !positional_values(inst)) {
        return a_.comp_.report(
            a_.u_, src, sema::error::TYPE_MISMATCH, "An array is initialized by position");
    }
    const auto  values{TRY([&]() -> result<std::vector<operand>> {
        if (!array_lit) { return positional_operands(inst, src); }
        auto rec{a_.record(inst)};
        rec.skip_ref().skip_ref().skip_u32();
        std::vector<operand> items;
        for (const auto item : rec.refs_field()) {
            items.emplace_back(TRY(a_.resolve_value(item, src)));
        }
        return items;
    }())};
    const auto& arr{type.get_data().as<types::array>()};
    auto&       elem{arr.underlying};
    const auto  len{TRY(analyzer::known_length(arr.len))};
    if (values.size() != len) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("Expected {} array element{}, found {}",
                                           len,
                                           string_utils::plural_suffix(len),
                                           values.size()));
    }

    if (a_.is_comptime()) {
        std::vector<stdx::option<ip::index>> elements;
        for (const auto& given : values) {
            const auto value{TRY(a_.coerce_to(given, elem, src, {.what = use_site::kind::STORE}))};
            elements.emplace_back(TRY(a_.require_comptime(value, src)));
        }

        return a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type);
    }

    const auto                           slot{a_.builder_.emit_alloca(type)};
    std::vector<stdx::option<ip::index>> known;
    for (u64 i{0}; const auto& given : values) {
        // A `[N]type` holds no runtime value
        if (elem.get_kind() != types::type_kind::TYPE) {
            const auto at{a_.builder_.emit_get_element_ptr(
                gir::value{slot, type}, {a_.usize_constant(i)}, elem)};
            const auto value{TRY(a_.coerce_to(given, elem, src, {.what = use_site::kind::STORE}))};
            known.emplace_back(a_.comptime_value(value));
            a_.builder_.emit_store(gir::value{at, elem}, TRY(a_.as_runtime(value, src)))
                .is_initializer = true;
        }

        ++i;
    }

    if (arr.null_terminated) {
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, type}, {a_.length_constant(arr.len)}, elem)};
        a_.builder_
            .emit_store(gir::value{at, elem},
                        a_.constant(a_.comp_.constants().intern(ip::zero_value{}, elem), elem))
            .is_initializer = true;
    }

    // Known elements leave a value vector folds may still read
    gir::value loaded{a_.builder_.emit_load(gir::value{slot, type}, type), type};
    if (known.size() == len && std::ranges::all_of(known, [](auto k) { return k.has_value(); })) {
        vectors{a_}.remember_built(
            loaded, a_.comp_.constants().intern(ip::aggregate_value{std::move(known)}, type));
    }

    return loaded;
}

auto analyzer::materialize(ip::index index, const source& src) -> result<gir::value> {
    auto& pool{comp_.constants()};

    // A copy, since materializing interns constants, which may move the pool's entries
    const ip::value value{pool.value_at(index)};
    auto&           type{*value.type};
    if (const auto agg{value.data.as_opt<ip::aggregate_value>()};
        agg && type.get_kind() == types::type_kind::SLICE) {
        return initializers{*this}.materialize_slice(*agg, type, src);
    }

    // A known vector is built lane by lane
    if (const auto vec{types::vector_of(type)}) {
        TRY(require_runtime(src));
        const auto agg{value.data.as_opt<ip::aggregate_value>()};
        if (!agg) {
            ASSERT(value.data.is<ip::undefined_value>(), "a known vector holds its lanes");
            return constant(index, type);
        }
        const std::vector<stdx::option<ip::index>> lanes{agg->elements};
        gir::value built{constant(comp_.constants().intern(ip::undefined_value{}, type), type)};
        for (usize i{0}; i < lanes.size(); ++i) {
            const auto lane{lanes[i].value_or(
                comp_.constants().intern(ip::undefined_value{}, vec->underlying))};
            built = gir::value{
                builder_.emit_vector_op(gir::instruction_kind::INSERT_LANE,
                                        {built, usize_constant(i), TRY(as_runtime(lane, src))},
                                        type),
                type};
        }
        return built;
    }

    if (is_bit_packed(type)) { return packed{*this}.materialize_packed(value, type, src); }

    // A long array of one repeated element is filled by a loop, not stored element by element
    if (const auto agg{value.data.as_opt<ip::aggregate_value>()};
        agg && type.get_kind() == types::type_kind::ARRAY &&
        agg->elements.size() >= HOISTED_ARRAY_MIN && agg->elements.front() &&
        std::ranges::all_of(agg->elements,
                            [&](const auto& e) { return e == agg->elements.front(); })) {
        const auto& arr{type.get_data().as<types::array>()};
        const auto  fill{TRY(
            initializers{*this}.materialized_element(*agg->elements.front(), arr.underlying, src))};
        const auto  slot{builder_.emit_alloca(type)};
        vectors{*this}.fill_array(slot, type, fill);
        if (arr.null_terminated) {
            const auto at{builder_.emit_get_element_ptr(
                gir::value{slot, type}, {length_constant(arr.len)}, arr.underlying)};
            builder_
                .emit_store(gir::value{at, arr.underlying},
                            constant(pool.intern(ip::zero_value{}, arr.underlying), arr.underlying))
                .is_initializer = true;
        }
        return gir::value{builder_.emit_load(gir::value{slot, type}, type), type};
    }

    // A long array of numbers is read from a hidden read-only global, not stored element by element
    if (const auto agg{value.data.as_opt<ip::aggregate_value>()};
        agg && type.get_kind() == types::type_kind::ARRAY &&
        agg->elements.size() >= HOISTED_ARRAY_MIN && is_plain_number_array(pool, *agg, type)) {
        const auto name{comp_.literal_global_name("arr_lit")};
        auto& global{comp_.gir().add_global(name, type, true, stdx::none, gir::linkage::INTERNAL)};
        global.const_init.emplace(index);
        return load(global_place(name, type, false));
    }
    if (const auto agg{value.data.as_opt<ip::aggregate_value>()}) {
        const auto slot{builder_.emit_alloca(type)};
        for (usize i{0}; i < agg->elements.size(); ++i) {
            const auto element{agg->elements[i]};
            if (!element) { continue; }
            auto&      elem_type{[&] -> types::type& {
                if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
                    return st->type_at(i);
                }
                if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
                    return *cl->captures[i].storage_type;
                }

                return type.get_data().as<types::array>().underlying;
            }()};
            const auto at{builder_.emit_get_element_ptr(
                gir::value{slot, type}, {usize_constant(i)}, elem_type)};
            builder_
                .emit_store(gir::value{at, elem_type},
                            TRY(initializers{*this}.materialized_element(*element, elem_type, src)))
                .is_initializer = true;
        }

        if (const auto arr{type.get_data().as_opt<types::array>()}; arr && arr->null_terminated) {
            auto&      elem{arr->underlying};
            const auto at{builder_.emit_get_element_ptr(
                gir::value{slot, type}, {length_constant(arr->len)}, elem)};
            builder_
                .emit_store(gir::value{at, elem},
                            constant(pool.intern(ip::zero_value{}, elem), elem))
                .is_initializer = true;
        }

        return gir::value{builder_.emit_load(gir::value{slot, type}, type), type};
    }

    if (const auto un{value.data.as_opt<ip::union_value>()}) {
        const auto& ut{type.get_data().as<types::union_t>()};
        const auto  slot{builder_.emit_alloca(type)};
        if (ut.is_untagged) {
            if (!un->payload.empty()) {
                const auto payload{TRY(as_runtime(un->payload.front(), src))};
                builder_.emit_store(gir::value{slot, type}, payload).is_initializer = true;
            }
        } else {
            const auto field{static_cast<usize>(
                std::ranges::find(ut.field_names, un->active_field) - ut.field_names.begin())};
            builder_.emit_set_union_tag(gir::value{slot, type}, static_cast<u32>(field));
            if (!un->payload.empty()) {
                auto& field_type{ut.type_at(field)};
                builder_
                    .emit_store(union_payload(gir::value{slot, type}, field, field_type),
                                TRY(initializers{*this}.materialized_element(
                                    un->payload.front(), field_type, src)))
                    .is_initializer = true;
            }
        }

        return gir::value{builder_.emit_load(gir::value{slot, type}, type), type};
    }

    return constant(index, type);
}

auto initializers::materialized_element(ip::index element, types::type& slot, const source& src)
    -> result<gir::value> {
    auto value{TRY(a_.as_runtime(element, src))};

    // A function item in a `dyn Fn` slot is its code behind the trampoline
    const auto erased{types::fat_callable_fn(slot)};
    const auto thin{value.type ? value.type->get_data().as_opt<types::function>() : stdx::none};
    if (!erased || !thin || thin->erased) { return value; }
    return gir::value{a_.builder_.emit_make_callable(std::move(value), stdx::none, slot), slot};
}

auto initializers::materialize_slice(const ip::aggregate_value& agg,
                                     types::type&               type,
                                     const source&              src) -> result<gir::value> {
    // Known bytes are read from one string constant
    const auto& slice{type.get_data().as<types::slice>()};
    auto&       elem{slice.underlying};
    if (const auto text{a_.known_bytes(agg, elem)}) { return a_.string_as_slice(*text, type); }

    // Other compile-time slices are backed by a stack array of their elements
    auto& backing{
        a_.comp_.ctx().get_array(elem.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE,
                                 slice.null_terminated,
                                 agg.elements.size(),
                                 elem)};
    const auto slot{a_.builder_.emit_alloca(backing)};
    for (usize i{0}; i < agg.elements.size(); ++i) {
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, backing}, {a_.usize_constant(i)}, elem)};
        const auto element{
            agg.elements[i].value_or(a_.comp_.constants().intern(ip::undefined_value{}, elem))};
        a_.builder_.emit_store(gir::value{at, elem}, TRY(materialized_element(element, elem, src)))
            .is_initializer = true;
    }

    if (slice.null_terminated) {
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{slot, backing}, {a_.usize_constant(agg.elements.size())}, elem)};
        a_.builder_
            .emit_store(gir::value{at, elem},
                        a_.constant(a_.comp_.constants().intern(ip::zero_value{}, elem), elem))
            .is_initializer = true;
    }

    const auto decayed{TRY(a_.slice_of_array(gir::value{slot, backing}, backing))};
    return gir::value{decayed.data, type};
}

} // namespace ghoti::sema::analysis
