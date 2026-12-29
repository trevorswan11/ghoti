#include "synthesized.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "gir/instruction.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "types.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::sema::analysis {

auto comp::synthesized::enum_valid_range(const nominal& n,
                                         types::type&   underlying,
                                         bool           non_exhaustive) const
    -> stdx::option<types::valid_range> {
    if (non_exhaustive) { return stdx::none; }
    return types::covering_range(n.enum_values, backing_bits(underlying));
}

auto comp::synthesized::backing_bits(const types::type& underlying) const -> u16 {
    return underlying.get_kind() == types::type_kind::INT ? types::int_width(underlying)
                                                          : static_cast<u16>(c_.ptr_bits());
}

auto comp::synthesized::enum_variant_words(const nominal& n, const types::type& underlying)
    -> gsl::span<const u64> {
    const auto each{(usize{backing_bits(underlying)} + 63) / 64};
    const auto out{make_uninit_span<u64>(c_.ctx_.arena, n.enum_values.size() * each)};
    for (usize i{0}; i < n.enum_values.size(); ++i) {
        std::ranges::copy(n.enum_values[i].to_words(each * 64), out.subspan(i * each).begin());
    }
    return out;
}

auto comp::synthesized::synthesize_enum(nominal&                                     n,
                                        gsl::span<const std::string>                 names,
                                        std::vector<big_int>                         values,
                                        types::type&                                 underlying,
                                        bool                                         non_exhaustive,
                                        gsl::span<const gsl::not_null<types::type*>> merged_from)
    -> void {
    if (n.state == nominal_state::RESOLVED) { return; }
    const auto variant_names{make_uninit_span<std::string_view>(c_.ctx_.arena, names.size())};
    for (usize i{0}; i < names.size(); ++i) { variant_names[i] = c_.lasting_name(names[i]); }

    const auto sources{
        make_uninit_span<gsl::not_null<types::type*>>(c_.ctx_.arena, merged_from.size())};
    std::ranges::copy(merged_from, sources.begin());
    n.enum_values = std::move(values);
    n.type->resolve<types::enum_t>(gsl::span<const ast::enum_expr::enumeration>{},
                                   non_exhaustive,
                                   underlying,
                                   c_.ctx_.pool.get_many_pending(0),
                                   *n.owner->source,
                                   gsl::span<const gsl::not_null<types::type*>>{sources},
                                   gsl::span<const std::string_view>{variant_names},
                                   stdx::option<ast::node_id>{},
                                   enum_valid_range(n, underlying, non_exhaustive),
                                   enum_variant_words(n, underlying));
    n.state       = nominal_state::RESOLVED;
    n.synthesized = true;
}

namespace {

// Each field's type, alignment and name, in the arena so the type outlives the analysis
struct field_spans {
    gsl::span<stdx::option<types::type&>>     types;
    gsl::span<stdx::option<types::alignment>> alignments;
    gsl::span<const std::string_view>         names;
    gsl::span<const bool>                     publics;
};

} // namespace

auto comp::synthesized::synthesize_struct(nominal&                         n,
                                          gsl::span<const synthetic_field> fields,
                                          bool                             is_extern,
                                          bool                             is_packed,
                                          bool                             is_declared) -> void {
    if (n.state == nominal_state::RESOLVED) { return; }
    const auto field_types{c_.ctx_.pool.get_many_pending(fields.size())};
    const auto alignments{c_.ctx_.arena.make_span<stdx::option<types::alignment>>(fields.size())};
    const auto names{make_uninit_span<std::string_view>(c_.ctx_.arena, fields.size())};
    const auto publics{make_uninit_span<bool>(c_.ctx_.arena, fields.size())};
    const auto mutables{make_uninit_span<bool>(c_.ctx_.arena, fields.size())};
    const auto markers{
        c_.ctx_.arena.make_span<gsl::span<const gsl::not_null<types::type*>>>(fields.size())};
    const auto valid{c_.ctx_.arena.make_span<stdx::option<types::valid_range>>(fields.size())};
    for (usize i{0}; i < fields.size(); ++i) {
        field_types[i] = *fields[i].type;
        alignments[i]  = fields[i].alignment;
        names[i]       = c_.lasting_name(fields[i].name);
        publics[i]     = fields[i].is_public;
        mutables[i]    = fields[i].is_mutable;
        markers[i]     = c_.lasting_markers(fields[i].markers);
        valid[i]       = fields[i].valid;
        n.synthetic_defaults.emplace_back(fields[i].default_value);
    }

    n.type->resolve<types::struct_t>(field_types,
                                     gsl::span<const ast::struct_expr::field>{},
                                     c_.ctx_.pool.get_many_pending(0),
                                     *n.owner->source,
                                     is_extern,
                                     is_packed,
                                     alignments,
                                     gsl::span<const std::string_view>{names},
                                     gsl::span<const bool>{publics},
                                     markers,
                                     stdx::option<types::type&>{},
                                     stdx::option<ast::node_id>{},
                                     false,
                                     false,
                                     valid,
                                     gsl::span<const bool>{},
                                     false,
                                     is_declared,
                                     gsl::span<const bool>{mutables});
    n.state       = nominal_state::RESOLVED;
    n.synthesized = true;
}

auto comp::synthesized::synthesize_union(nominal&                         n,
                                         gsl::span<const synthetic_field> fields,
                                         synthetic_union                  shape) -> void {
    if (n.state == nominal_state::RESOLVED) { return; }
    const auto field_types{c_.ctx_.pool.get_many_pending(fields.size())};
    const auto names{make_uninit_span<std::string_view>(c_.ctx_.arena, fields.size())};
    const auto markers{
        c_.ctx_.arena.make_span<gsl::span<const gsl::not_null<types::type*>>>(fields.size())};
    for (usize i{0}; i < fields.size(); ++i) {
        field_types[i] = *fields[i].type;
        names[i]       = c_.lasting_name(fields[i].name);
        markers[i]     = c_.lasting_markers(fields[i].markers);
    }

    n.type->resolve<types::union_t>(field_types,
                                    gsl::span<const ast::union_expr::field>{},
                                    c_.ctx_.pool.get_many_pending(0),
                                    *n.owner->source,
                                    !shape.tagged,
                                    shape.is_extern,
                                    shape.is_packed,
                                    shape.tag_enum,
                                    gsl::span<const std::string_view>{names},
                                    markers);
    n.state       = nominal_state::RESOLVED;
    n.synthesized = true;
}

auto merge_key_hash::operator()(const merge_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.lhs.get()))};
    h.combine(static_cast<u64>(std::bit_cast<uptr>(key.rhs.get())));
    return h.finalize();
}

auto comp::synthesized::merged_enum(const merge_key& key) -> stdx::option<types::type&> {
    const auto found{c_.merges_.find(key)};
    if (found == c_.merges_.end()) { return stdx::none; }
    return *found->second;
}

auto comp::synthesized::remember_merge(const merge_key& key, types::type& merged) -> void {
    c_.merges_.emplace(key, &merged);
}

auto synthesized::analyze_merge_enums(inst_id inst) -> result<operand> {
    const auto&                                d{a_.mod().data_of(inst)};
    const auto&                                src{a_.src_of(inst)};
    auto&                                      ctx{a_.comp_.ctx()};
    std::array<gsl::not_null<types::type*>, 2> sides{&a_.builtin(types::type_kind::VOID_),
                                                     &a_.builtin(types::type_kind::VOID_)};
    for (usize i{0}; i < 2; ++i) {
        const auto side_ref{i == 0 ? d.bin.lhs : d.bin.rhs};
        const auto side_src{as_inst(side_ref).transform([&](inst_id s) { return a_.src_of(s); })};
        const auto value{TRY(a_.resolve_value(side_ref, src))};
        const auto index{a_.comptime_value(value)};
        const bool is_type{index && a_.comp_.constants().is_type(*index)};
        auto&      side{is_type ? a_.comp_.constants().type_at(*index) : a_.type_of(value)};
        if (!is_type || side.get_kind() != types::type_kind::ENUM) {
            const bool is_bool{side.get_kind() == types::type_kind::BOOL};
            return a_.comp_.report(a_.u_,
                                   side_src.value_or(src),
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("'||' merges two enum types, but found '{}'{}",
                                               ctx.type_display_name(side),
                                               is_bool ? "; use 'or' for a logical or" : ""));
        }

        TRY(a_.comp_.require_fields(a_.u_, side_src.value_or(src), side));
        sides[i] = &side;
    }

    auto&           lhs{*sides[0]};
    auto&           rhs{*sides[1]};
    const merge_key key{.lhs = &lhs, .rhs = &rhs};
    if (const auto known{comp::synthesized{a_.comp_}.merged_enum(key)}) {
        return a_.interned_type(*known);
    }

    const auto lhs_n{a_.comp_.nominal_of(lhs)};
    const auto rhs_n{a_.comp_.nominal_of(rhs)};
    ASSERT(lhs_n && rhs_n, "Sema declares every nominal type it reaches");

    // The left enum keeps its values, so widening from it changes no bits
    const auto&              lhs_en{lhs.get_data().as<types::enum_t>()};
    const auto&              rhs_en{rhs.get_data().as<types::enum_t>()};
    std::vector<std::string> names;
    std::vector<big_int>     values;
    for (usize i{0}; i < lhs_en.variant_count(); ++i) {
        names.emplace_back(lhs_en.variant_names[i]);
        values.emplace_back(lhs_n->enum_values[i]);
    }

    // A tag only the right has follows the largest value so far
    big_int next{};
    for (const auto& v : values) { next = std::max(next, v + big_int{i128{1}}); }
    for (usize i{0}; i < rhs_en.variant_count(); ++i) {
        // A name both have is one tag
        const std::string name{rhs_en.variant_names[i]};
        if (std::ranges::contains(names, name)) { continue; }
        names.emplace_back(name);
        values.emplace_back(next);
        next = next + big_int{i128{1}};
    }

    // The tag type of either side that holds every value, else the narrowest integer that does
    const auto                  holds_all{[&](const types::type& candidate) {
        return std::ranges::all_of(values, [&](const big_int& v) {
            return types::comptime_int_fits(v, candidate, a_.comp_.ptr_bits());
        });
    }};
    gsl::not_null<types::type*> tag_type{&lhs_en.underlying};
    if (!holds_all(*tag_type)) {
        tag_type = &rhs_en.underlying;
        if (!holds_all(*tag_type)) {
            const bool negative{
                std::ranges::any_of(values, [](const big_int& v) { return v.is_negative(); })};
            // The narrowest power-of-two width from 8 bits up, capped at the widest integer
            constexpr u32 WIDEST{std::numeric_limits<u16>::max()};
            u32           bits{8};
            while (bits < WIDEST && !holds_all(ctx.get_int(static_cast<u16>(bits), negative))) {
                bits = std::min(bits * 2, WIDEST);
            }
            tag_type = &ctx.get_int(static_cast<u16>(bits), negative);
        }
    }

    auto&                                            n{a_.comp_.declare_nominal(
        a_.u_, inst, types::type_kind::ENUM, {a_.interned_type(lhs), a_.interned_type(rhs)})};
    const std::array<gsl::not_null<types::type*>, 2> sources{&lhs, &rhs};
    comp::synthesized{a_.comp_}.synthesize_enum(n,
                                                names,
                                                std::move(values),
                                                *tag_type,
                                                lhs_en.non_exhaustive || rhs_en.non_exhaustive,
                                                sources);
    comp::synthesized{a_.comp_}.remember_merge(key, *n.type);
    return a_.interned_type(*n.type);
}

auto synthesized::widen_enum(const operand& op, types::type& target, const source& src)
    -> result<operand> {
    auto&       from{a_.type_of(op)};
    const auto& from_en{from.get_data().as<types::enum_t>()};
    const auto& to_en{target.get_data().as<types::enum_t>()};

    // A known value is the variant of the same name
    if (const auto known{a_.comptime_value(op)}) {
        const auto name{a_.variant_name(*known)};
        ASSERT(name, "only an exhaustive enum widens, so its known value is a variant");
        return a_.enum_constant(target, *name, src);
    }

    // A one-tag enum's zero-bit value holds nothing to compare, so it is that tag
    if (from_en.variant_count() == 1) {
        return a_.enum_constant(target, from_en.variant_names.front(), src);
    }

    const auto from_n{a_.comp_.nominal_of(from)};
    const auto to_n{a_.comp_.nominal_of(target)};
    ASSERT(from_n && to_n, "Sema declares every nominal type it reaches");

    // Each tag whose value moved, from its old value to its new one
    std::vector<std::pair<big_int, big_int>> remaps;
    for (usize i{0}; i < from_en.variant_count(); ++i) {
        for (usize j{0}; j < to_en.variant_count(); ++j) {
            if (from_en.variant_names[i] != to_en.variant_names[j]) { continue; }
            if (from_n->enum_values[i] != to_n->enum_values[j]) {
                remaps.emplace_back(from_n->enum_values[i], to_n->enum_values[j]);
            }

            break;
        }
    }

    auto&            pool{a_.comp_.constants()};
    auto&            from_tag{from_en.underlying};
    auto&            to_tag{to_en.underlying};
    auto&            bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto       value{TRY(a_.as_runtime(op, src))};
    const gir::value src_int{
        a_.builder_.emit_cast(gir::instruction_kind::WIDEN_CAST, value, from_tag), from_tag};
    gir::value dst_int{
        types::is_same_unqualified(from_tag, to_tag)
            ? src_int
            : gir::value{a_.builder_.emit_cast(gir::instruction_kind::INT_CAST, src_int, to_tag),
                         to_tag}};

    // A tag whose value moved is rewritten, and any other value keeps its bits
    if (!remaps.empty()) {
        const gir::value slot{a_.builder_.emit_alloca(to_tag), to_tag};
        a_.builder_.emit_store(slot, dst_int).is_initializer = true;
        for (const auto& [old_value, new_value] : remaps) {
            const auto is_tag{a_.builder_.emit_binary(
                gir::instruction_kind::EQ,
                src_int,
                a_.constant(intern_int(pool, old_value, from_tag), from_tag),
                bool_type)};
            const auto rewrite{a_.new_segment()};
            const auto next{a_.new_segment()};
            a_.builder_.emit_cond_goto(gir::value{is_tag, bool_type}, rewrite, next);
            a_.switch_to(rewrite);
            a_.builder_.emit_store(slot, a_.constant(intern_int(pool, new_value, to_tag), to_tag));
            a_.emit_goto(next);
            a_.switch_to(next);
        }

        dst_int = gir::value{a_.builder_.emit_load(slot, to_tag), to_tag};
    }

    return operand{gir::value{
        a_.builder_.emit_cast(gir::instruction_kind::WIDEN_CAST, dst_int, target), target}};
}

auto synthesized::is_any_error(const types::type& type) -> bool {
    if (type.get_kind() != types::type_kind::STRUCT) { return false; }
    const auto n{a_.comp_.nominal_of(type)};
    return n && !n->in_call && a_.comp_.is_prelude_source(*n->owner) && n->name == "AnyError";
}

auto synthesized::to_any_error(const operand& op, const source& src) -> result<operand> {
    auto&       from{a_.type_of(op)};
    const auto& tag{from.get_data().as<types::enum_t>().underlying};
    if (a_.domain_of(tag).bits > 64) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' has a tag wider than 64 bits, which an 'AnyError' "
                                           "can't hold",
                                           a_.comp_.ctx().type_display_name(from)));
    }

    const auto convert{TRY(a_.comp_.prelude_decl("__ghoti_any_error", a_.u_, src))};
    const auto generic{convert.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.__ghoti_any_error` is a generic function");

    std::vector<call_arg> args;
    args.emplace_back(call_arg{.value = operand{a_.interned_type(from)}});
    args.emplace_back(call_arg{.value = op});
    return a_.call_generic(*generic->fn, std::move(args), src, src);
}

auto synthesized::known_field(ip::index object, std::string_view name, const source& src)
    -> result<stdx::option<ip::index>> {
    const auto field{TRY(a_.comptime_field(object, name, src))};
    return a_.comptime_value(field);
}

auto synthesized::builtin_enum(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto  desc{TRY(a_.descriptor(args, "@Enum", "EnumInfo", src))};
    const auto& pool{a_.comp_.constants()};
    const auto  failed{[&](std::string_view what) -> result<operand> {
        return a_.comp_.report(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, fmt::format("'@Enum': {}", what));
    }};

    const auto tag_index{TRY(known_field(desc, "tag_type", src))};
    const auto fields_index{TRY(known_field(desc, "fields", src))};
    const auto exhaustive_index{TRY(known_field(desc, "exhaustive", src))};
    if (!tag_index || !pool.is_type(*tag_index)) {
        return failed("descriptor is missing 'tag_type'");
    }
    const auto fields{fields_index ? known_as<ip::aggregate_value>(pool, *fields_index)
                                   : stdx::none};
    if (!fields) { return failed("descriptor is missing 'fields'"); }
    const auto exhaustive{exhaustive_index ? known_as<bool>(pool, *exhaustive_index) : stdx::none};
    if (!exhaustive) { return failed("descriptor is missing 'exhaustive'"); }

    // Reading the fields can intern, which may move what the pool holds
    const bool non_exhaustive{!*exhaustive};
    auto&      tag_type{pool.type_at(*tag_index)};

    std::vector<std::string>                   names;
    std::vector<big_int>                       values;
    const std::vector<stdx::option<ip::index>> elements{fields->elements};
    for (const auto element : elements) {
        if (!element) {
            return failed("every element of 'fields' needs a compile-time 'name' and 'value'");
        }

        const auto name_index{TRY(known_field(*element, "name", src))};
        const auto value_index{TRY(known_field(*element, "value", src))};
        const auto name{name_index ? known_as<std::string>(pool, *name_index) : stdx::none};
        const auto value{value_index ? int_of(pool, *value_index) : stdx::none};
        if (!name || !value) {
            return failed("every element of 'fields' needs a compile-time 'name' and 'value'");
        }

        if (!types::comptime_int_fits(*value, tag_type, a_.comp_.ptr_bits())) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::LITERAL_OUT_OF_RANGE,
                                   messages::value_out_of_range(a_.comp_.ctx(), *value, tag_type));
        }
        names.emplace_back(*name);
        values.emplace_back(*value);
    }

    auto& n{a_.comp_.declare_nominal(a_.u_, inst, types::type_kind::ENUM, {desc})};
    comp::synthesized{a_.comp_}.synthesize_enum(
        n, names, std::move(values), tag_type, non_exhaustive, {});
    return a_.interned_type(*n.type);
}

auto synthesized::descriptor_fields(ip::index        desc,
                                    std::string_view builtin_name,
                                    bool             is_struct,
                                    const source&    src) -> result<std::vector<synthetic_field>> {
    const auto& pool{a_.comp_.constants()};
    const auto  failed{[&](std::string_view what) -> result<std::vector<synthetic_field>> {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("'{}': {}", builtin_name, what));
    }};

    const auto fields_index{TRY(known_field(desc, "fields", src))};
    const auto fields{fields_index ? known_as<ip::aggregate_value>(pool, *fields_index)
                                   : stdx::none};
    if (!fields) { return failed("descriptor is missing 'fields'"); }

    const std::vector<stdx::option<ip::index>> elements{fields->elements};
    const auto missing{is_struct
                           ? "every element of 'fields' needs a compile-time 'name', 'type'"
                           : "every element of 'fields' needs a compile-time 'name' and 'type'"};
    std::vector<synthetic_field> out;
    for (const auto element : elements) {
        if (!element) { return failed(missing); }
        const auto name_index{TRY(known_field(*element, "name", src))};
        const auto type_index{TRY(known_field(*element, "type", src))};
        const auto name{name_index ? known_as<std::string>(pool, *name_index) : stdx::none};
        if (!name || !type_index || !pool.is_type(*type_index)) { return failed(missing); }

        // A built field obeys what a written one does
        if (name->empty()) { return failed("a field needs a name, which `\"\"` isn't"); }
        if (std::ranges::any_of(out, [&](const synthetic_field& f) { return f.name == *name; })) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::DUPLICATE_FIELD,
                fmt::format("'{}': two fields are named '{}'", builtin_name, *name));
        }
        if (pool.type_at(*type_index).get_kind() == types::type_kind::NORETURN) {
            return failed(
                fmt::format("field '{}' can't be a 'noreturn', which has no values", *name));
        }
        synthetic_field field{.name = *name, .type = &pool.type_at(*type_index)};
        if (const auto markers_index{TRY(known_field(*element, "markers", src))}) {
            const auto markers{known_as<ip::aggregate_value>(pool, *markers_index)};
            const auto not_types{fmt::format("field '{}' markers must be types", field.name)};
            if (!markers) { return failed(not_types); }
            for (const auto marker : markers->elements) {
                if (!marker || !pool.is_type(*marker)) { return failed(not_types); }
                field.markers.emplace_back(&pool.type_at(*marker));
            }
        }
        if (!is_struct) {
            out.emplace_back(std::move(field));
            continue;
        }

        // A default is a pointer to the value, known at compile time
        const auto default_option{TRY(known_field(*element, "default_value", src))};
        const auto default_index{default_option ? option_payload(pool, *default_option)
                                                : stdx::none};
        if (default_index) {
            const auto& default_data{pool.value_at(*default_index).data};
            if (const auto pointed{default_data.as_opt<ip::address_value>()};
                pointed && pointed->pointee.size() == 1) {
                field.default_value = pointed->pointee.front();
            } else {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::COMPTIME_EVALUATION_FAILED,
                                       "A field's 'default_value' must point at a value known at "
                                       "compile time");
            }
        }

        const auto align_index{TRY(known_field(*element, "alignment", src))};
        const auto held{align_index ? option_payload(pool, *align_index) : stdx::none};
        const auto requested{held ? int_of(pool, *held) : stdx::none};
        const auto alignment{requested ? requested->to_u128().value_or(0) : u128{0}};
        if (held && (!requested || alignment == 0 || (alignment & (alignment - 1)) != 0)) {
            return failed(fmt::format("field '{}' alignment {} is not a power of two",
                                      field.name,
                                      requested ? requested->to_string() : "?"));
        }

        const auto pub_index{TRY(known_field(*element, "is_pub", src))};
        const auto is_pub{pub_index ? known_as<bool>(pool, *pub_index) : stdx::none};
        if (alignment != 0) {
            field.alignment = types::make_alignment(static_cast<u64>(alignment));
        }
        field.is_public = is_pub && *is_pub;
        const auto mut_index{TRY(known_field(*element, "is_mut", src))};
        const auto is_mut{mut_index ? known_as<bool>(pool, *mut_index) : stdx::none};
        field.is_mutable = is_mut && *is_mut;
        out.emplace_back(std::move(field));
    }

    return out;
}

auto synthesized::descriptor_excludes(ip::index                     desc,
                                      std::vector<synthetic_field>& fields,
                                      bool                          plain_layout,
                                      const source&                 src) -> result<void> {
    const auto& pool{a_.comp_.constants()};
    const auto  list_index{TRY(known_field(desc, "fields", src))};
    const auto  list{list_index ? known_as<ip::aggregate_value>(pool, *list_index) : stdx::none};
    if (!list) { return {}; }
    // Reading a field interns, which may move the list
    const std::vector<stdx::option<ip::index>> elements{list->elements};
    for (usize i{0}; i < fields.size() && i < elements.size(); ++i) {
        if (!elements[i]) { continue; }
        const auto option{TRY(known_field(*elements[i], "excludes", src))};
        const auto range{option ? option_payload(pool, *option) : stdx::none};
        if (!range) { continue; }
        const auto first_index{TRY(known_field(*range, "first", src))};
        const auto last_index{TRY(known_field(*range, "last", src))};
        const auto first{first_index ? int_of(pool, *first_index) : stdx::none};
        const auto last{last_index ? int_of(pool, *last_index) : stdx::none};
        if (!first || !last || *last < *first) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   fmt::format("'@Struct': field '{}' excludes need 'first' no "
                                               "greater than 'last'",
                                               fields[i].name));
        }

        const auto reported{a_.comp_.report_count()};
        fields[i].valid = a_.field_valid_range(
            sema::excluded_values{.lo = *first, .hi = *last}, *fields[i].type, plain_layout, src);
        if (a_.comp_.report_count() != reported) { return stdx::err{stop::POISON}; }
    }

    return {};
}

auto synthesized::builtin_struct(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto  desc{TRY(a_.descriptor(args, "@Struct", "StructInfo", src))};
    const auto& pool{a_.comp_.constants()};
    const auto  layout_index{TRY(known_field(desc, "layout", src))};
    const auto  layout{layout_index ? a_.variant_name(*layout_index) : stdx::none};
    if (!layout) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "'@Struct': descriptor is missing 'layout'");
    }
    const bool is_extern{*layout == "extern" || *layout == "extern_packed"};
    const bool is_packed{*layout == "packed" || *layout == "extern_packed"};
    const bool is_declared{*layout == "declared"};

    auto fields{TRY(descriptor_fields(desc, "@Struct", true, src))};
    TRY(descriptor_excludes(desc, fields, !is_extern && !is_packed, src));
    const auto is_tuple_index{TRY(known_field(desc, "is_tuple", src))};
    const auto is_tuple{is_tuple_index ? known_as<bool>(pool, *is_tuple_index) : stdx::none};
    const auto anonymous_at{TRY(known_field(desc, "is_anonymous", src))};
    const auto unnamed{anonymous_at ? known_as<bool>(pool, *anonymous_at) : stdx::none};
    // Only a declared struct that isn't bit-packed has a field to write apart from the rest
    const bool structural{(is_tuple && *is_tuple) || (unnamed && *unnamed)};
    const bool has_mut{std::ranges::any_of(fields, &synthetic_field::is_mutable)};
    if (has_mut && (structural || (is_packed && !is_extern))) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_MUTABLE_FIELD,
                               "'@Struct': a packed struct, a tuple or an anonymous struct can't "
                               "have a `mut` field");
    }
    if (is_tuple && *is_tuple) {
        return built_tuple(fields, is_extern, is_packed || is_declared, src);
    }
    const auto anonymous_index{TRY(known_field(desc, "is_anonymous", src))};
    const auto anonymous{anonymous_index ? known_as<bool>(pool, *anonymous_index) : stdx::none};
    if (anonymous && *anonymous) { return built_anonymous(fields, *layout != "auto", src); }

    auto& n{a_.comp_.declare_nominal(a_.u_, inst, types::type_kind::STRUCT, {desc})};
    comp::synthesized{a_.comp_}.synthesize_struct(n, fields, is_extern, is_packed, is_declared);
    return a_.interned_type(*n.type);
}

auto synthesized::built_tuple(gsl::span<const synthetic_field> fields,
                              bool                             is_extern,
                              bool                             is_fixed,
                              const source&                    src) -> result<operand> {
    const auto failed{[&](std::string what) -> result<operand> {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("'@Struct': {}", what));
    }};
    if (is_fixed) { return failed("a tuple's layout is '.auto' or '.extern'"); }

    // A tuple's fields are its elements in order, with nothing of their own
    std::vector<gsl::not_null<types::type*>> elements;
    for (usize i{0}; i < fields.size(); ++i) {
        const auto& field{fields[i]};
        if (field.name != fmt::to_string(i)) {
            return failed(
                fmt::format("field {} of a tuple is named '{}', not '{}'", i, i, field.name));
        }
        if (field.default_value || field.alignment || !field.markers.empty()) {
            return failed(fmt::format("field '{}' of a tuple can't have a default value, an "
                                      "alignment or markers",
                                      field.name));
        }
        elements.emplace_back(field.type);
    }

    return a_.interned_type(*TRY(type_checks{a_}.tuple_type(elements, is_extern, src)));
}

auto synthesized::built_anonymous(gsl::span<const synthetic_field> fields,
                                  bool                             has_layout,
                                  const source&                    src) -> result<operand> {
    const auto failed{[&](std::string what) -> result<operand> {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("'@Struct': {}", what));
    }};
    if (has_layout) { return failed("an anonymous struct's layout is '.auto'"); }

    // An anonymous struct's fields are public whatever the descriptor says
    std::vector<std::string_view>            names;
    std::vector<gsl::not_null<types::type*>> types;
    for (const auto& field : fields) {
        if (field.default_value || field.alignment || !field.markers.empty()) {
            return failed(fmt::format("field '{}' of an anonymous struct can't have a default "
                                      "value, an alignment or markers",
                                      field.name));
        }
        names.emplace_back(field.name);
        types.emplace_back(field.type);
    }

    return a_.interned_type(*TRY(type_checks{a_}.anonymous_struct_type(names, types, src)));
}

auto synthesized::builtin_tuple(gsl::span<const ref> args, const source& src) -> result<operand> {
    const auto failed{[&](std::string_view what) -> result<operand> {
        return a_.comp_.report(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, fmt::format("'@Tuple': {}", what));
    }};
    if (args.size() != 1) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ARITY_MISMATCH,
                               fmt::format("'@Tuple' expects 1 argument, found {}", args.size()));
    }

    // The element types are a slice known at compile time, even in a runtime body
    auto&      ctx{a_.comp_.ctx()};
    auto&      type_type{a_.builtin(types::type_kind::TYPE)};
    auto&      types_type{ctx.get_slice(types::mut::CONSTANT, false, type_type)};
    const auto listed{[&] -> result<operand> {
        const auto scope{a_.comptime_scope()};
        const auto given{TRY(a_.resolve_value(args.front(), src))};
        return a_.coerce_to(given, types_type, src, {.what = use_site::kind::STORE});
    }()};
    if (!listed && listed.error() != stop::RUNTIME) { return stdx::err{listed.error()}; }
    const auto  known{listed ? a_.comptime_value(*listed) : stdx::none};
    const auto& pool{a_.comp_.constants()};
    const auto  listing{known ? known_as<ip::aggregate_value>(pool, *known) : stdx::none};
    if (!listing) { return failed("its element types must be a slice known at compile time"); }

    const std::vector<stdx::option<ip::index>> values{listing->elements};
    std::vector<gsl::not_null<types::type*>>   elements;
    for (const auto value : values) {
        if (!value || !pool.is_type(*value)) { return failed("every element must be a type"); }
        elements.emplace_back(&pool.type_at(*value));
    }

    return a_.interned_type(*TRY(type_checks{a_}.tuple_type(elements, false, src)));
}

auto synthesized::builtin_union(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto desc{TRY(a_.descriptor(args, "@Union", "UnionInfo", src))};
    auto&      pool{a_.comp_.constants()};
    const auto read_bool{[&](std::string_view name) -> result<stdx::option<bool>> {
        const auto index{TRY(known_field(desc, name, src))};
        const auto value{index ? known_as<bool>(pool, *index) : stdx::none};
        return value ? stdx::option<bool>{*value} : stdx::option<bool>{};
    }};
    const auto is_extern{TRY(read_bool("is_extern"))};
    const auto is_packed{TRY(read_bool("is_packed"))};
    const auto tagged{TRY(read_bool("tagged"))};
    for (const auto& [value, name] : {std::pair{is_extern, "is_extern"},
                                      std::pair{is_packed, "is_packed"},
                                      std::pair{tagged, "tagged"}}) {
        if (!value) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   fmt::format("'@Union': descriptor is missing '{}'", name));
        }
    }

    const auto failed{[&](std::string what) -> result<operand> {
        return a_.comp_.report(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, fmt::format("'@Union': {}", what));
    }};

    // `tag_type` defaults to empty, so a descriptor without it is a `union(enum)`
    stdx::option<types::type&> tag_enum;
    const auto                 tag_option{TRY(known_field(desc, "tag_type", src))};
    const auto tag_index{tag_option ? option_payload(pool, *tag_option) : stdx::none};
    if (tag_index && pool.is_type(*tag_index)) {
        auto& tag{pool.type_at(*tag_index)};
        if (tag.get_kind() != types::type_kind::ENUM) {
            return failed(fmt::format("'tag_type' must hold an enum, found '{}'",
                                      a_.comp_.ctx().type_display_name(tag)));
        }

        if (!*tagged || *is_extern || *is_packed) {
            return failed("only a tagged Ghoti union can name a 'tag_type'");
        }

        tag_enum.emplace(tag);
    }

    const auto fields{TRY(descriptor_fields(desc, "@Union", false, src))};

    // Every field names a variant of the tag enum, and every variant has a field
    if (tag_enum) {
        const auto& variants{tag_enum->get_data().as<types::enum_t>().variant_names};
        for (const auto& field : fields) {
            if (!std::ranges::contains(variants, field.name)) {
                return failed(fmt::format("field '{}' is not a variant of '{}'",
                                          field.name,
                                          a_.comp_.ctx().type_display_name(*tag_enum)));
            }
        }

        if (variants.size() != fields.size()) {
            return failed(fmt::format("every variant of '{}' needs a field",
                                      a_.comp_.ctx().type_display_name(*tag_enum)));
        }
    }

    auto& n{a_.comp_.declare_nominal(a_.u_, inst, types::type_kind::UNION, {desc})};
    comp::synthesized{a_.comp_}.synthesize_union(n,
                                                 fields,
                                                 {.tagged    = *tagged,
                                                  .is_extern = *is_extern,
                                                  .is_packed = *is_packed,
                                                  .tag_enum  = tag_enum});
    return a_.interned_type(*n.type);
}

} // namespace ghoti::sema::analysis
