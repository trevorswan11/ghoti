#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "addresses.hh"
#include "arith.hh"
#include "ast/id.hh"
#include "attributes.hh"
#include "bounded_bodies.hh"
#include "bounds.hh"
#include "drops.hh"
#include "frames.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "heap_bytes.hh"
#include "index.hh"
#include "indexables.hh"
#include "iteration.hh"
#include "module/sema/error.hh"
#include "modules.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "target/info.hh"
#include "tuples.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/valid_range.hh"
#include "types/vectors.hh"
#include "vectors.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto is_tagged_union(const types::type& type) -> bool {
    const auto ut{type.get_data().as_opt<types::union_t>()};
    return ut && !ut->is_untagged;
}

} // namespace

auto analyzer::spill(const gir::value& v, types::type& type, bool to_entry) -> place {
    if (to_entry) {
        // What is built on entry has no line, so a debugger stops after it as it does a prologue
        const auto here{builder_.get_location()};
        builder_.set_location(stdx::none);
        const auto back{gsl::finally([&] { builder_.set_location(here); })};
        const auto slot{builder_.emit_alloca_in_entry(type)};
        builder_.emit_store_in_entry(slot, v);
        return place{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = false};
    }

    const auto slot{builder_.emit_alloca(type)};
    builder_.emit_store(slot, v).is_initializer = true;
    return place{.address = gir::value{slot, type}, .pointee = &type, .is_mutable = false};
}

auto analyzer::load(const place& p) -> gir::value {
    if (p.packed) { return packed{*this}.packed_read(p); }
    if (p.lane) {
        return gir::value{builder_.emit_vector_op(gir::instruction_kind::EXTRACT_LANE,
                                                  {p.lane->vector, p.lane->index},
                                                  *p.pointee),
                          *p.pointee};
    }

    // A load reads through the place's type, but the value it gives is plain
    auto& pointee{*p.pointee};
    auto& plain{*comp_.ctx().pool.value_type(pointee)};
    if (pointee.is_volatile() && types::is_value_type(pointee.get_kind())) {
        return gir::value{builder_.emit_load(p.address, pointee), plain};
    }

    const gir::value loaded{builder_.emit_load(p.address, pointee, p.alignment), plain};
    // A field that excludes values tells the optimizer so where it's read
    if (p.ranged) {
        auto& segment{*builder_.get_segment()};
        segment.get_instructions().back()->valid =
            *segment.arena().make<types::valid_range>(p.ranged->valid);
    }
    return loaded;
}

auto analyzer::settle(const place& p) -> place {
    if (!p.pending) { return p; }
    return place{
        .address    = union_payload(p.pending->union_address, p.pending->index, *p.pointee),
        .pointee    = p.pointee,
        .is_mutable = p.is_mutable,
        .poly       = p.poly,
        .indirect   = p.indirect,
    };
}

auto analyzer::read(const place& p, const source& src) -> result<gir::value> {
    if (p.pending) {
        TRY(check_active_field(p.pending->union_address, p.pending->index, p.pending->name, src));
    }

    TRY(type_checks{*this}.check_sized(*p.pointee, "read or written through a pointer", src));
    return load(settle(p));
}

auto analyzer::global_place(std::string_view symbol, types::type& type, bool is_mutable) -> place {
    const auto address{builder_.emit_global_addr(std::string{symbol}, type, !is_mutable)};
    return place{.address = gir::value{address, type}, .pointee = &type, .is_mutable = is_mutable};
}

auto analyzer::live_global_place(const global_ref& global) -> place {
    // Its storage is written at runtime even when the binding itself can't be
    const auto address{builder_.emit_global_addr(std::string{global.symbol}, *global.type, false)};
    return place{.address    = gir::value{address, *global.type},
                 .pointee    = global.type,
                 .is_mutable = global.is_mutable};
}

auto analyzer::address_of(ref r, const source& src) -> result<place> {
    TRY(require_runtime(src));

    // A read of a `let mut` is addressed where the variable lives, not through a copy
    if (const auto inst{as_inst(r)}; inst && mod().tag_of(*inst) == tag::load) {
        const auto target{TRY(resolve(mod().data_of(*inst).un.operand, src))};
        if (const auto p{target.as_opt<place>()}; p && p->address.type) { return *p; }
    }

    // A `let mut` global is addressed where it lives, not through its read value
    if (const auto inst{as_inst(r)};
        inst && mod().tag_of(*inst) == tag::decl_val &&
        mod().decl_at(decl_id{mod().data_of(*inst).un.aux}).has(decl_flags::MUT)) {
        const auto use{TRY(analyze_decl_val(*inst, true))};
        if (const auto p{use.as_opt<place>()}) { return *p; }
    }

    auto op{TRY(resolve(r, src))};

    // `@field(x, name)` of a runtime value is addressed where the field lives, as `x.name` is
    if (op.is<gir::value>()) {
        auto field{TRY(field_builtin_place(r))};
        if (field && field->is<place>()) { op = std::move(*field); }
    }
    if (const auto p{op.as_opt<place>()}) {
        if (!p->pending && !p->address.type) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "A `let mut` with no type has no storage until a store gives it "
                                "one; write its type to take its address");
        }

        return settle(*p);
    }

    if (const auto s{op.as_opt<slot_value>()}) {
        return place{.address = s->address, .pointee = s->type, .is_mutable = s->is_mutable};
    }

    if (const auto g{op.as_opt<global_ref>()}) { return live_global_place(*g); }
    if (const auto g{op.as_opt<global_const>()}) {
        return global_place(g->symbol, *g->type, false);
    }

    if (op.is<enum_literal>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "an enum literal has no address; give it its enum type first");
    }

    if (op.is<anon_init>()) { return untyped_address(src); }
    if (op.is<comptime_place>()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ADDRESS_OF,
                            "Cannot take the address of a `comptime let mut`; it has no storage");
    }
    if (op.is<function_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "A function has no storage to address here; take `^f` for its code");
    }

    // A module constant is addressed where its global lives, so every address of it is the same
    if (const auto decl{declared_global(r)}; decl && op.is<ip::index>()) {
        const auto symbol{comp_.lasting_name(TRY(global_symbol(*decl, src)))};
        return global_place(symbol, type_of(op), false);
    }

    // So is a local `const`, captured or not, which a borrow of it may leave the function with
    if (const auto global{TRY(local_constant_place(r, op, src))}) { return *global; }

    // A value with no storage is spilled into a slot
    const auto inst{as_inst(r)};
    const bool binding{inst && is_binding(mod().tag_of(*inst))};

    // A known aggregate read through a constant is built once for every read
    if (!binding) {
        if (const auto built{TRY(entry_aggregate(op, src))}) { return *built; }
    }
    const bool to_entry{binding && (op.is<ip::index>() || mod().tag_of(*inst) == tag::param)};

    // An untyped constant is spilled at the type it defaults to
    const auto value{TRY([&] -> result<gir::value> {
        if (const auto built{to_entry ? entry_strings_.find(*inst) : entry_strings_.end()};
            built != entry_strings_.end()) {
            return built->second;
        }

        const auto here{builder_.get_segment()};
        if (!to_entry || !op.is<ip::index>() || here->get_id() == gir::segment_id{0}) {
            return as_runtime(op, src);
        }

        // A constant is built on entry too, so its slot is ready wherever the binding is read
        const bool was_splicing{builder_.is_splicing()};
        builder_.set_segment(*gir_fn_->get_segment(gir::segment_id{0}));
        builder_.set_splice(true);
        const auto back{gsl::finally([&] {
            builder_.set_segment(*here);
            builder_.set_splice(was_splicing);
        })};
        return as_runtime(op, src);
    }())};
    auto&      type{*value.type};
    auto       slot{spill(value, type, to_entry)};
    if (inst && !binding && !scratch_) { TRY(drops{*this}.keep_borrowed(*inst, slot)); }
    // A slot stored where it is first used only dominates that use, so only an entry slot is kept
    if (binding && !scratch_ && (to_entry || !op.is<gir::value>())) {
        // A by-value parameter is the function's own copy, as writable as a `let mut`
        slot.is_mutable =
            slot.is_mutable || (mod().tag_of(*inst) == tag::param && op.is<gir::value>());
        // An immutable pointer or reference binding never changes, so its reads keep the value
        const bool unchanged{op.is<gir::value>() && types::pointee_of(type)};
        values_.insert_or_assign(
            *inst,
            slot_value{.address    = slot.address,
                       .type       = &type,
                       .is_mutable = slot.is_mutable,
                       .known      = comptime_value(op),
                       .origin     = unchanged ? stdx::option<gir::value>{value} : stdx::none});
    }

    return slot;
}

auto analyzer::binding_view(ref r, types::type& type) -> types::type& {
    // A slice's own type says whether its elements may be written, whatever binds it
    const auto kind{type.get_kind()};
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION) { return type; }

    const auto inst{as_inst(r)};
    if (!inst) { return type; }
    auto& pool{comp_.ctx().pool};
    switch (mod().tag_of(*inst)) {
    case tag::param:
    case tag::load:      return *pool.with_const(type, false);
    case tag::let_value: return *pool.with_const(type, true);
    default:             return type;
    }
}

namespace {

// A pointer or reference whose pointee may be written: `mut?` isn't, since a call decides it
[[nodiscard]] auto writable_through(const types::type& type) -> bool {
    return !type.is_constant() && !type.is_poly();
}

// An array's `.ptr` writes its elements when the array's place may be written, `volatile` kept
[[nodiscard]] auto array_ptr_mut(const place& array) -> types::mutability_modifiers {
    const auto mut{array.pointee->get_key().get_mut()};
    return array.is_mutable ? mut & ~types::mut::CONSTANT : mut;
}

} // namespace

auto element_view(sema::context& ctx, types::type& elem, bool constant) -> types::type& {
    if (types::pointee_of(elem) || elem.get_kind() == types::type_kind::SLICE) { return elem; }
    return *ctx.pool.with_const(elem, constant);
}

auto analyzer::through_pointer(const place& base, const source& src, bool checked)
    -> result<place> {
    // The address is typed by what it points to, as every place's is
    auto& type{*base.pointee};
    if (const auto r{type.get_data().as_opt<types::reference>()}) {
        const auto loaded{load(base)};
        return place{.address    = gir::value{loaded.data, r->underlying},
                     .pointee    = &r->underlying,
                     .is_mutable = writable_through(type),
                     .poly       = type.is_poly(),
                     .indirect   = true};
    }

    if (const auto p{type.get_data().as_opt<types::pointer>()}) {
        const auto loaded{load(base)};
        if (checked) { TRY(check_not_null(loaded, src)); }
        return place{.address    = gir::value{loaded.data, p->underlying},
                     .pointee    = &p->underlying,
                     .is_mutable = writable_through(type),
                     .alignment  = p->alignment,
                     .poly       = type.is_poly(),
                     .indirect   = true};
    }

    return base;
}

auto analyzer::private_field_error(const types::type&     type,
                                   const types::struct_t& st,
                                   usize                  idx) const -> out_of_reach {
    return comp::modules{comp_}.out_of_reach_of(
        *u_.source,
        st.enclosing,
        st.field_access(idx),
        idx < st.ast_fields.size()
            ? stdx::option<ast::node_id>{ast::node_id{st.ast_fields[idx].name}}
            : stdx::none,
        st.field_names[idx],
        fmt::format(
            "Field '{}' of '{}'", st.field_names[idx], comp_.ctx().type_display_name(type)));
}

auto analyzer::field_index(types::type& type, std::string_view name, const source& src)
    -> result<usize> {
    TRY(comp_.require_fields(u_, src, type));
    const auto names{[&] -> gsl::span<const std::string_view> {
        if (const auto st{type.get_data().as_opt<types::struct_t>()}) { return st->field_names; }

        if (const auto ut{type.get_data().as_opt<types::union_t>()}) { return ut->field_names; }
        return {};
    }()};
    const auto node{src.as_opt<ast::node_id>()};
    const auto step{node ? u_.source->ast.get_as_opt<ast::dot_expr>(*node) : stdx::none};
    const bool reported{step && step->is_destructured};
    if (const auto found{index_of(names, name)}) {
        // A field without `pub` is only reached from the module that declares its type
        const auto st{type.get_data().as_opt<types::struct_t>()};
        if (st && !may_use_field(*st, *found)) {
            if (reported) { return stdx::err{stop::POISON}; }
            auto hidden{private_field_error(type, *st, *found)};
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_PRIVATE_ACCESS,
                                std::move(hidden.message),
                                stdx::none,
                                std::move(hidden.fixes));
        }

        attributes{*this}.warn_deprecated_field(type, *found, src);
        lsp_index{*this}.note_field(src, type, *found);
        return *found;
    }

    if (reported) { return stdx::err{stop::POISON}; }
    auto help{node ? sema::spelling_help_for(name, sema::name_span_of(u_.source->ast, *node), names)
                   : sema::spelling_help{}};
    return comp_.report(
        u_,
        src,
        sema::error::UNDECLARED_IDENTIFIER,
        fmt::format("Type '{}' has no field named '{}'", comp_.ctx().type_display_name(type), name),
        help.note,
        std::move(help.fixes));
}

auto analyzer::comptime_only_field(const types::type& type, std::string_view name) -> bool {
    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto at{st ? index_of(st->field_names, name) : stdx::none};
    const auto field{at ? st->fields[*at] : stdx::none};
    return field &&
           (types::is_comptime_numeric(field->get_kind()) || types::holds_type_values(*field));
}

auto analyzer::field_name_at(const types::type& type, usize index) -> std::string_view {
    if (const auto st{type.get_data().as_opt<types::struct_t>()}) { return st->field_names[index]; }
    return type.get_data().as<types::union_t>().field_names[index];
}

auto analyzer::field_place(const place& object, std::string_view name, const source& src)
    -> result<place> {
    const auto base{TRY(through_pointer(object, src))};
    auto&      type{*base.pointee};
    auto&      ctx{comp_.ctx()};
    TRY(bounded_bodies{*this}.stand_in_field(type, name, src));
    if (const auto s{type.get_data().as_opt<types::slice>()}) {
        const bool is_len{name == "len"};
        if (!is_len && name != "ptr") {
            return comp_.report(u_,
                                src,
                                sema::error::UNDECLARED_IDENTIFIER,
                                fmt::format("Type '{}' has no field named '{}'",
                                            ctx.type_display_name(type),
                                            name));
        }

        auto& field_type{is_len ? builtin(types::type_kind::USIZE)
                                : ctx.get_slot_pointer(type.get_key().get_mut(), s->underlying)};
        const auto at{builder_.emit_get_element_ptr(
            base.address,
            {usize_constant(is_len ? SLICE_LEN_FIELD : SLICE_PTR_FIELD)},
            field_type)};
        return place{
            .address    = gir::value{at, field_type},
            .pointee    = &field_type,
            .is_mutable = base.is_mutable,
            .non_null   = !is_len,
        };
    }

    if (type.get_kind() != types::type_kind::STRUCT && type.get_kind() != types::type_kind::UNION) {
        if (type.is_poison()) { return stdx::err{stop::POISON}; }
        return no_field(type, name, src);
    }

    // A name a `@[flatten]` field brings in is that field's
    TRY(comp_.require_fields(u_, src, type));
    if (const auto hop{TRY(promoted_hop(type, name, src))}) {
        const auto through{TRY(field_place(base, field_name_at(type, *hop), src))};
        return field_place(through, name, src);
    }

    const auto index{TRY(field_index(type, name, src))};
    if (is_bit_packed(type)) {
        return packed{*this}.packed_place(base, index, packed{*this}.field_type_at(type, index));
    }
    if (const auto ut{type.get_data().as_opt<types::union_t>()}) {
        auto& declared{ut->type_at(index)};
        auto& field_type{declared};
        if (ut->is_untagged) {
            return place{.address    = gir::value{base.address.data, field_type},
                         .pointee    = &field_type,
                         .is_mutable = base.is_mutable,
                         .poly       = base.poly,
                         .indirect   = base.indirect};
        }

        // The payload's address waits, since a read checks the tag first
        return place{
            .address    = {},
            .pointee    = &field_type,
            .is_mutable = base.is_mutable,
            .pending    = union_field{.union_address = base.address,
                                      .index         = index,
                                      .name          = ut->field_names[index]},
            .poly       = base.poly,
            .indirect   = base.indirect,
        };
    }

    // A volatile struct's fields are volatile too
    const auto& st{type.get_data().as<types::struct_t>()};
    auto&       field_type{*comp_.ctx().pool.with_volatile(st.type_at(index), type.is_volatile())};
    const auto at{builder_.emit_get_element_ptr(base.address, {usize_constant(index)}, field_type)};
    // A `mut` field is written whatever reached its struct
    const bool is_mut_field{st.is_field_mutable(index)};
    return place{
        .address    = gir::value{at, field_type},
        .pointee    = &field_type,
        .is_mutable = base.is_mutable || is_mut_field,
        .alignment  = base.alignment,
        .poly       = base.poly && !is_mut_field,
        .indirect   = base.indirect,
        .ranged     = st.valid_of(index).transform([&](const types::valid_range& valid) {
            return ranged_field{.valid = valid, .name = st.field_names[index]};
        }),
    };
}

auto analyzer::analyze_field_val(inst_id inst) -> result<operand> {
    auto       rec{record(inst)};
    const auto object_ref{*rec.ref_field()};
    const auto name{rec.str_field()};
    const auto bits{rec.u32_field()};
    const bool proven{(bits & flags::PROVEN) != 0};
    // A loop's lowering calls `builtin`'s own helpers, which no program names
    if ((bits & flags::PRELUDE) != 0) { return comp_.prelude_decl(name, u_, src_of(inst)); }
    auto value{TRY([&] {
        const auto origin{break_origin_scope(object_ref, src_of(inst))};
        return field_value(object_ref, name, src_of(inst), !proven);
    }())};

    // A module's `@[testing]` function may only be named to be called
    const auto object{TRY(resolve(object_ref, src_of(inst)))};
    if (const auto m{object.as_opt<module_ref>()};
        m && (value.is<function_ref>() || value.is<generic_ref>())) {
        const auto decl{modules{*this}.module_decl(*m, name)};
        if (auto testing{decl ? attributes{*this}.testing_use_name(*m->target, *decl, value)
                              : stdx::none}) {
            testing_refs_.insert_or_assign(inst, std::move(*testing));
        }
    }

    return value;
}

auto analyzer::field_value(ref object_ref, std::string_view name, const source& src, bool checked)
    -> result<operand> {
    const auto object{TRY(tuples{*this}.resolve_object(object_ref, src))};
    if (const auto m{object.as_opt<module_ref>()}) {
        return declaration_use(TRY(modules{*this}.module_member(*m, name, src)), false, src);
    }

    TRY(bounded_bodies{*this}.stand_in_field(type_of(object), name, src));

    // A closure's `.thunk` is its body, which takes the environment as its first argument
    if (const auto body{comp_.closure_body(type_of(object))}; body && name == "thunk") {
        return function_ref{&*body};
    }

    if (const auto pack{object.as_opt<pack_ref>()}) {
        if (name != "len") {
            return comp_.report(
                u_,
                src,
                sema::error::MALFORMED_PACK_USE,
                fmt::format("A parameter pack's only field is 'len', not '{}'", name));
        }
        return operand{comp_.constants().intern(u64{packs_[pack->index].size()},
                                                builtin(types::type_kind::USIZE))};
    }

    // A tuple's `len` is how many elements its type lists
    if (const auto tuple{tuples{*this}.indexed_tuple(object)}; tuple && name == "len") {
        return operand{
            comp_.constants().intern(u64{tuple->fields.size()}, builtin(types::type_kind::USIZE))};
    }

    // A field through a compile-time address reads the memory it names
    if (const auto field{TRY(memory_field(object, name, src))}) { return *field; }
    if (const auto memory{TRY(memory_target(object, src))}) {
        // A pointer or reference to a stored slice reads the slice's own fields
        const auto held{load_comptime(*memory)};
        if (type_of(held).get_kind() == types::type_kind::SLICE) {
            if (const auto field{TRY(memory_field(held, name, src))}) { return *field; }
            if (const auto known{comptime_value(held)}) {
                return comptime_field(*known, name, src);
            }
        }
        const auto field{TRY(comptime_field_place(*memory, name, src))};
        return load_comptime(field.as<comptime_place>());
    }

    // An immutable binding with memory of its own is read there
    if (const auto at{object.as_opt<comptime_place>()}) {
        const auto field{TRY(comptime_field_place(*at, name, src))};
        const auto place{field.as_opt<comptime_place>()};
        return place ? load_comptime(*place) : field;
    }

    // A known address's field at compile time is the field of the value it holds
    if (is_comptime() && types::pointee_of(type_of(object))) {
        if (const auto referent{TRY(comptime_referent(object, src))}) {
            // A referent slice viewing comptime memory reads its view
            if (const auto field{TRY(memory_field(operand{*referent}, name, src))}) {
                return *field;
            }
            return comptime_field(*referent, name, src);
        }
    }

    if (const auto index{comptime_value(object)}) {
        if (comp_.constants().is_type(*index)) {
            return declaration_use(
                TRY(bounds{*this}.member_of(comp_.constants().type_at(*index), name, src)),
                false,
                src);
        }

        // A runtime body reads a known string slice through a copy of it
        const auto& known{comp_.constants().value_at(*index)};
        const auto  slice_type{known.type};
        if (!is_comptime() && known.data.is<std::string>() && slice_type &&
            slice_type->get_kind() == types::type_kind::SLICE) {
            // Building the slice interns constants, which may move `known`
            const auto built{TRY(as_runtime(object, src))};
            const auto copy{spill(built, *slice_type, false)};
            const auto field{TRY(field_place(copy, name, src))};
            return operand{TRY(read(field, src))};
        }

        // A runtime body reads through a known address where its value is stored
        if (is_comptime() || !known.data.is<ip::address_value>()) {
            return comptime_field(*index, name, src);
        }
    }

    // A field that only exists at compile time has no storage to read
    if (const auto g{object.as_opt<global_const>()};
        g && (is_comptime() || comptime_only_field(*g->type, name))) {
        return comptime_field(g->value, name, src);
    }

    if (object.is<function_ref>() || object.is<generic_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("A function has no field named '{}'; call it to use what "
                                        "it returns",
                                        name));
    }

    if (object.is<enum_literal>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("An enum literal has no field named '{}'; patterns in a "
                                        "list are separated by commas",
                                        name));
    }
    TRY(require_runtime(src));

    // A bit-packed value's field is its bits, read without storing the value
    if (const auto v{object.as_opt<gir::value>()}; v && is_bit_packed(type_of(object))) {
        auto&      type{type_of(object)};
        const auto index{TRY(field_index(type, name, src))};
        return operand{packed{*this}.packed_extract(
            *v, type, index, packed{*this}.field_type_at(type, index))};
    }

    const auto object_place{TRY(address_of(object_ref, src))};
    const auto base{TRY(through_pointer(object_place, src, checked))};
    auto&      type{*base.pointee};
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        if (name == "len") { return length_value(arr->len); }

        if (name == "ptr") {
            auto&      ptr_type{comp_.ctx().get_slot_pointer(array_ptr_mut(base), arr->underlying)};
            const auto at{builder_.emit_get_element_ptr(
                base.address, {usize_constant(ARRAY_PTR_FIELD)}, ptr_type)};
            return gir::value{at, ptr_type};
        }
    }

    const auto field{TRY(field_place(base, name, src))};
    // A tagged union is read where it is used, so its tag is checked in place
    if (is_tagged_union(*field.pointee)) {
        const auto settled{settle(field)};
        return slot_value{
            .address = settled.address, .type = settled.pointee, .is_mutable = settled.is_mutable};
    }

    // An unchecked read, like `@field`'s, doesn't check a union's active field
    if (!checked) {
        // An aggregate is read where it lies so`&@field()` refers to it in place
        const auto settled{settle(field)};
        if (types::is_structural(settled.pointee->get_kind()) && !settled.packed && !settled.lane &&
            !settled.alignment) {
            return slot_value{.address    = settled.address,
                              .type       = settled.pointee,
                              .is_mutable = settled.is_mutable};
        }
        return operand{load(settled)};
    }
    return operand{TRY(read(field, src))};
}

auto analyzer::analyze_field_ptr(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  object_ref{*rec.ref_field()};
    const auto  name{rec.str_field()};
    const auto  bits{rec.u32_field()};
    auto        out{TRY(field_ptr(inst, object_ref, name, (bits & flags::ASSIGNED) != 0, src))};

    // A destructuring's match proved this variant active, so its payload needs no check
    const auto field{out.as_opt<place>()};
    if ((bits & flags::PROVEN) != 0 && field && field->pending) { return operand{settle(*field)}; }
    return out;
}

auto analyzer::field_ptr(inst_id          inst,
                         ref              object_ref,
                         std::string_view name,
                         bool             assigned,
                         const source&    src) -> result<operand> {
    const auto object{TRY(tuples{*this}.resolve_object(object_ref, src))};
    const auto origin{break_origin_scope(object_ref, src)};
    // A tuple's `len` is its type's, so it names no storage
    if (const auto tuple{tuples{*this}.indexed_tuple(object)};
        tuple && name == "len" && !assigned) {
        return operand{
            comp_.constants().intern(u64{tuple->fields.size()}, builtin(types::type_kind::USIZE))};
    }
    // `T.member` and `module.member` name the member's own storage
    const auto index{comptime_value(object)};
    const auto m{object.as_opt<module_ref>()};
    if (m || (index && comp_.constants().is_type(*index))) {
        auto member{TRY(m ? modules{*this}.module_member(*m, name, src)
                          : bounds{*this}.member_of(comp_.constants().type_at(*index), name, src))};
        if (is_comptime()) {
            if (const auto g{member.as_opt<global_const>()}) {
                addressed_globals_.insert_or_assign(inst, g->symbol);
                return g->value;
            }
            return member;
        }

        if (const auto g{member.as_opt<global_ref>()}) {
            if (gir_fn_) {
                used_globals_.emplace_back<body_reach::global>(
                    {g->symbol, g->type, g->is_mutable, src});
                if (g->is_mutable) { mutable_globals_.insert_or_assign(inst, g->symbol); }
            }
            return global_place(g->symbol, *g->type, true);
        }

        if (const auto g{member.as_opt<global_const>()}) {
            return global_place(g->symbol, *g->type, false);
        }

        return member;
    }

    // A stored slice's length is assigned where the slice is kept
    if (assigned && name == "len") {
        auto slot{TRY(memory_target(object, src))};
        if (const auto p{object.as_opt<comptime_place>()}; p && !slot) { slot = *p; }
        if (slot && type_of(operand{*slot}).get_kind() == types::type_kind::SLICE) {
            slot->path.emplace_back<comptime_step>({.index = static_cast<u32>(SLICE_LEN_FIELD),
                                                    .type  = &builtin(types::type_kind::USIZE)});
            return operand{std::move(*slot)};
        }
    }

    // A field through a compile-time address is a field of the memory it names
    if (const auto field{TRY(memory_field(object, name, src))}) { return *field; }
    if (const auto memory{TRY(memory_target(object, src))}) {
        return comptime_field_place(*memory, name, src);
    }

    // A compile-time reference's field is the field of what it holds, also where one is kept
    const auto kept{object.as_opt<comptime_place>()};
    const bool reads{kept && type_of(object).get_kind() == types::type_kind::REFERENCE};
    const auto held{reads ? load_comptime(*kept) : object};
    if (const auto referent{TRY(comptime_referent(held, src))}; referent && !assigned) {
        return comptime_field(*referent, name, src);
    }

    // A field of a compile-time value is known so reading it needs no storage
    if (const auto known{comptime_value(object)}) {
        if (!assigned) { return comptime_field(*known, name, src); }
        if (auto field{TRY(comptime_field(*known, name, src))};
            type_of(field).get_kind() == types::type_kind::REFERENCE) {
            return field;
        }
    }

    if (const auto g{object.as_opt<global_const>()};
        g && !assigned && (is_comptime() || comptime_only_field(*g->type, name))) {
        return comptime_field(g->value, name, src);
    }

    // A runtime body folding a condition can't read a runtime local
    if (is_comptime() && gir_fn_ && (object.is<place>() || object.is<slot_value>())) {
        return comp_.needs_runtime(u_, src);
    }

    if (const auto memory{object.as_opt<comptime_place>()}) {
        return comptime_field_place(*memory, name, src);
    }

    // A field of a global is named at compile time to take its address
    if (const auto global{object.as_opt<global_ref>()}; global && is_comptime()) {
        auto& type{*global->type};
        TRY(comp_.require_fields(u_, src, type));
        if (type.get_kind() == types::type_kind::STRUCT && !is_bit_packed(type) &&
            !TRY(promoted_hop(type, name, src))) {
            const auto field_at{TRY(field_index(type, name, src))};
            auto&      field{type.get_data().as<types::struct_t>().type_at(field_at)};
            auto       path{global->path};
            path.emplace_back(field_at);
            return global_ref{global->symbol, &field, std::move(path)};
        }
    }

    if (is_comptime()) {
        // A slice or array has only `.len` and `.ptr`
        auto&      viewed{type_of(object)};
        const auto kind{types::pointee_of(viewed).value_or(viewed).get_kind()};
        if ((kind == types::type_kind::SLICE || kind == types::type_kind::ARRAY) && name != "len" &&
            name != "ptr") {
            return no_field(types::pointee_of(viewed).value_or(viewed), name, src);
        }

        // A field of a value only the running program holds
        return comp_.needs_runtime(u_, src);
    }

    const auto base{TRY(address_of(object_ref, src))};

    // An array's length is its type's so it names no storage
    if (const auto arr{base.pointee->get_data().as_opt<types::array>()};
        arr && name == "len" && !assigned) {
        return length_value(arr->len);
    }

    // An array's `.ptr` is the address of its first element
    if (const auto arr{base.pointee->get_data().as_opt<types::array>()};
        arr && name == "ptr" && !assigned) {
        auto&      ptr_type{comp_.ctx().get_slot_pointer(array_ptr_mut(base), arr->underlying)};
        const auto at{builder_.emit_get_element_ptr(
            base.address, {usize_constant(ARRAY_PTR_FIELD)}, ptr_type)};
        return operand{gir::value{at, ptr_type}};
    }

    auto field{TRY(field_place(base, name, src))};

    // Assigning a tagged union's field makes it the active one before the value is computed
    if (assigned && field.pending) {
        builder_.emit_set_union_tag(field.pending->union_address,
                                    static_cast<u32>(field.pending->index));
        // The payload's address comes before the value too
        return settle(field);
    }

    return field;
}

auto analyzer::index_operand(ref index_ref, const source& src) -> result<gir::value> {
    const auto  quiet{without_origin_hint()};
    const auto  index{TRY(resolve_value(index_ref, src))};
    const auto& type{type_of(index)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    if (type.get_kind() == types::type_kind::COMPTIME_INT || waits_for_type(index)) {
        return as_runtime(
            TRY(coerce_to(
                index, builtin(types::type_kind::USIZE), src, {.what = use_site::kind::STORE})),
            src);
    }

    if (!types::is_integer(type.get_kind())) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("An index must be an integer; found '{}'",
                                        comp_.ctx().type_display_name(type)));
    }

    // An address offset is signed, so a narrower unsigned index is widened first
    if (types::as_integer(type) && types::is_unsigned_integer(type) &&
        types::int_width(type) < comp_.ptr_bits()) {
        return as_runtime(
            TRY(coerce_to(
                index, builtin(types::type_kind::USIZE), src, {.what = use_site::kind::STORE})),
            src);
    }

    return as_runtime(index, src);
}

auto analyzer::bounds_check(const gir::value& index,
                            const gir::value& bound,
                            bool              sentinel,
                            const source&     src) -> result<void> {
    auto&      usize_type{builtin(types::type_kind::USIZE)};
    const auto index_bits{
        index.type && types::as_integer(*index.type) ? types::int_width(*index.type) : u16{0}};
    auto&      compared_type{index_bits > comp_.ptr_bits() ? comp_.ctx().get_int(index_bits, false)
                                                           : usize_type};
    const auto as_compared{[&](const gir::value& v) {
        if (v.type && types::is_same_unqualified(*v.type, compared_type)) { return v; }
        return gir::value{builder_.emit_cast(gir::instruction_kind::INT_CAST, v, compared_type),
                          compared_type};
    }};

    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto ok{
        builder_.emit_binary(sentinel ? gir::instruction_kind::LE : gir::instruction_kind::LT,
                             as_compared(index),
                             as_compared(bound),
                             bool_type)};
    return guard(gir::value{ok, bool_type}, gir::checks::INDEX_OUT_OF_BOUNDS, src);
}

auto analyzer::elem_place(const place& object, ref index_ref, const source& src, bool written)
    -> result<place> {
    // A raw pointer indexes the items from where it points, whatever they are, the index read first
    if (const auto pointer{object.pointee->get_data().as_opt<types::pointer>()}) {
        TRY(type_checks{*this}.check_sized(pointer->underlying, "indexed through a pointer", src));
        const auto index{TRY(index_operand(index_ref, src))};
        const auto base{TRY(through_pointer(object, src))};
        auto&      elem{*base.pointee};
        const auto at{builder_.emit_get_element_ptr(
            gir::value{base.address.data, *object.pointee}, {index}, elem)};
        // An item keeps what the step to it leaves of the pointer's alignment
        const auto& stepped{
            *TRY(arith{*this}.stepped_pointer(*object.pointee, operand{index}, src))};
        return place{.address    = gir::value{at, elem},
                     .pointee    = &elem,
                     .is_mutable = writable_through(*object.pointee),
                     .alignment  = stepped.get_data().as<types::pointer>().alignment};
    }

    const auto base{TRY(through_pointer(object, src))};
    const auto index{TRY(index_operand(index_ref, src))};
    auto&      type{*base.pointee};
    auto&      ctx{comp_.ctx()};
    const bool safety{runtime_safety()};

    // A known index past a known length is an error now, a sentinel slot still readable
    const auto known{index.is_constant() ? int_of(comp_.constants(), index.constant_index())
                                         : stdx::none};
    const auto out_of_bounds{[&](u64 len, bool sentinel) -> result<void> {
        const auto small{known ? known->to_i128() : stdx::none};
        const i128 readable{static_cast<i128>(len) + (sentinel ? 1 : 0)};
        if (!known || (small && *small >= 0 && *small < readable)) { return {}; }
        return comp_.report(
            u_,
            src,
            sema::error::SLICE_OUT_OF_BOUNDS,
            fmt::format("Index {} is out of bounds for a length of {}", known->to_string(), len));
    }};

    // A lane is read from and written into the vector loaded after its index
    if (const auto vec{types::vector_of(type)}) {
        if (const auto len{vec->len.known()}) { TRY(out_of_bounds(*len, false)); }
        stdx::option<gir::value> loaded;
        if (!written) { loaded.emplace(builder_.emit_load(base.address, type), type); }
        if (safety && !index.data.is<ip::index>()) {
            TRY(bounds_check(index, length_constant(vec->len), false, src));
        }

        if (!loaded) { loaded.emplace(builder_.emit_load(base.address, type), type); }
        return place{.address    = base.address,
                     .pointee    = &vec->underlying,
                     .is_mutable = base.is_mutable,
                     .lane       = vector_lane_at{.index = index, .vector = *loaded},
                     .poly       = base.poly,
                     .indirect   = base.indirect};
    }

    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        if (const auto len{arr->len.known()}) { TRY(out_of_bounds(*len, arr->null_terminated)); }
        if (safety) {
            TRY(bounds_check(index, length_constant(arr->len), arr->null_terminated, src));
        }

        // An element is as writable as the path to its array
        auto&      elem{element_view(ctx, arr->underlying, !base.is_mutable)};
        const auto at{builder_.emit_get_element_ptr(base.address, {index}, elem)};
        return place{
            .address    = gir::value{at, elem},
            .pointee    = &elem,
            .is_mutable = base.is_mutable,
            .alignment  = TRY(arith{*this}.stepped_alignment(
                base.alignment, arr->underlying, operand{index}, src)),
            .poly       = base.poly,
            .indirect   = base.indirect,
        };
    }

    if (const auto s{type.get_data().as_opt<types::slice>()}) {
        auto&      ptr_type{ctx.get_slot_pointer(
            type.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE, s->underlying)};
        const auto ptr_slot{builder_.emit_get_element_ptr(
            base.address, {usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
        const auto ptr{builder_.emit_load(gir::value{ptr_slot, ptr_type}, ptr_type)};
        if (safety) {
            auto&            usize_type{builtin(types::type_kind::USIZE)};
            const auto       len_slot{builder_.emit_get_element_ptr(
                base.address, {usize_constant(SLICE_LEN_FIELD)}, usize_type)};
            const gir::value bound{builder_.emit_load(gir::value{len_slot, usize_type}, usize_type),
                                   usize_type};
            // A sentinel slice's terminator sits at its length, readable like an array's
            TRY(bounds_check(index, bound, s->null_terminated, src));
        }

        auto&      elem{element_view(ctx, s->underlying, type.is_constant())};
        const auto at{builder_.emit_get_element_ptr(gir::value{ptr, ptr_type}, {index}, elem)};
        return place{.address    = gir::value{at, elem},
                     .pointee    = &elem,
                     .is_mutable = writable_through(type),
                     .alignment  = TRY(arith{*this}.stepped_alignment(
                         s->alignment, s->underlying, operand{index}, src)),
                     .indirect   = true};
    }

    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        fmt::format("Can only index slices, arrays, and pointers; found '{}'{}",
                                    ctx.type_display_name(type),
                                    indexables{*this}.hint_for(type)));
}

auto analyzer::indexed_module(const module_ref& m, const source& src) -> result<operand> {
    return comp_.report(
        u_,
        src,
        sema::error::TYPE_MISMATCH,
        fmt::format("'{0}' is a module, which has names and no items; write `{0}.X`", m.name));
}

auto analyzer::checked_step(inst_id inst) -> bool {
    const auto  node{src_of(inst).as_opt<ast::node_id>()};
    const auto& tree{u_.source->ast};
    if (!node) { return false; }
    // Only a list pattern reads by position, which a module or a type has none of
    const auto why{comp_.reported()[comp_.diagnostic_count() - 1].get_error()};
    if (const auto index{tree.get_as_opt<ast::index_expr>(*node)}) {
        return index->is_destructured &&
               (why == sema::error::TYPE_USED_AS_VALUE || why == sema::error::TYPE_MISMATCH);
    }
    const auto dot{tree.get_as_opt<ast::dot_expr>(*node)};
    if (!dot || !dot->is_nested_step) { return false; }
    return why == sema::error::UNDECLARED_IDENTIFIER || why == sema::error::ILLEGAL_PRIVATE_ACCESS;
}

auto analyzer::analyze_elem_val(inst_id inst) -> result<operand> {
    const auto& d{mod().data_of(inst)};
    const auto& src{src_of(inst)};
    const auto  object{TRY(tuples{*this}.resolve_object(d.bin.lhs, src))};
    const auto  origin{break_origin_scope(d.bin.lhs, src)};
    if (const auto m{object.as_opt<module_ref>()}) { return indexed_module(*m, src); }
    if (const auto pack{object.as_opt<pack_ref>()}) { return pack_elem(*pack, d.bin.rhs, src); }
    if (const auto tuple{tuples{*this}.indexed_tuple(object)}) {
        const auto at{TRY(tuples{*this}.tuple_index(*tuple, d.bin.rhs, src))};
        return field_value(d.bin.lhs, tuple->field_names[at], src);
    }
    if (const auto view{TRY(indexables{*this}.view_of(d.bin.lhs, inst, object, src))}) {
        return indexables{*this}.as_view(d.bin.lhs, *view, [&] { return analyze_elem_val(inst); });
    }
    if (const auto element{TRY(memory_element(object, d.bin.rhs, src))}) {
        return load_comptime(*element);
    }

    if (const auto memory{TRY(memory_target(object, src))}) {
        const auto element{TRY(pointee_elem_place(*memory, object, d.bin.rhs, src))};
        return load_comptime(element.as<comptime_place>());
    }
    // Arrays in or via comptime memory read there, while a pointer slot is its own
    if (const auto memory{object.as_opt<comptime_place>()}) {
        const auto element{TRY(comptime_elem_place(*memory, d.bin.rhs, src))};
        return load_comptime(element.as<comptime_place>());
    }

    if (!object.is<module_ref>() && vectors{*this}.vector_read(type_of(object))) {
        return vectors{*this}.vector_lane(object, d.bin.rhs, src);
    }

    // A known reference to a slice indexes the slice it refers to, not the reference
    if (const auto pointee{types::pointee_of(type_of(object))};
        pointee && type_of(object).get_kind() == types::type_kind::REFERENCE &&
        pointee->get_kind() == types::type_kind::SLICE) {
        if (const auto referent{TRY(comptime_referent(object, src))}) {
            const auto slice{comptime_value(*referent)};
            const auto at{comptime_value(TRY(resolve_value(d.bin.rhs, src)))};
            if (slice && at) { return comptime_elem(*slice, *at, src); }
        }
    }

    // A runtime body reads a string's bytes where the string is stored
    const auto index{comptime_value(object)};
    const auto known_data{index && !comp_.constants().is_type(*index)
                              ? stdx::option<const ip::value&>{comp_.constants().value_at(*index)}
                              : stdx::none};
    const bool text{known_data && known_data->data.is<std::string>()};

    // A global's address is indexed where the global is stored, unless its value is known too
    const auto address{known_data ? known_data->data.as_opt<ip::address_value>() : stdx::none};
    const bool storage{address && address->pointee.empty()};
    // Elements that only exist at compile time, like `comptime_int` fields, have no storage
    const bool comptime_only{types::holds_type_values(type_of(object))};
    if (index && ((!text && !storage) || is_comptime() || comptime_only)) {
        if (const auto at{comptime_value(TRY(resolve_value(d.bin.rhs, src)))}) {
            return comptime_elem(*index, *at, src);
        }
    }

    if (const auto g{object.as_opt<global_const>()}; g && is_comptime()) {
        if (const auto at{comptime_value(TRY(resolve_value(d.bin.rhs, src)))}) {
            return comptime_elem(g->value, *at, src);
        }
    }

    TRY(require_runtime(src));
    const auto object_place{TRY(address_of(d.bin.lhs, src))};
    return operand{load(TRY(elem_place(object_place, d.bin.rhs, src)))};
}

auto analyzer::analyze_elem_ptr(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  object_ref{*rec.ref_field()};
    const auto  index_ref{*rec.ref_field()};
    const bool  mutated{(rec.u32_field() & flags::MUTATED) != 0};
    const auto  object{TRY(tuples{*this}.resolve_object(object_ref, src))};
    const auto  origin{break_origin_scope(object_ref, src)};

    if (const auto m{object.as_opt<module_ref>()}) { return indexed_module(*m, src); }

    // A pack's element is the value it holds, a slice reached in its slot
    if (const auto pack{object.as_opt<pack_ref>()}) {
        auto element{TRY(pack_elem(*pack, index_ref, src))};
        if (const auto slot{element.as_opt<slot_value>()}; slot && !is_comptime()) {
            return operand{
                place{.address = slot->address, .pointee = slot->type, .is_mutable = false}};
        }

        return element;
    }

    // A tuple's element is the field its compile-time index names
    if (const auto tuple{tuples{*this}.indexed_tuple(object)}) {
        const auto at{TRY(tuples{*this}.tuple_index(*tuple, index_ref, src))};
        return field_ptr(inst, object_ref, tuple->field_names[at], false, src);
    }
    if (const auto view{TRY(indexables{*this}.view_of(object_ref, inst, object, src))}) {
        return indexables{*this}.as_view(object_ref, *view, [&] { return analyze_elem_ptr(inst); });
    }

    // An element through a compile-time slice or address is an element of the memory it names
    if (const auto element{TRY(memory_element(object, index_ref, src))}) {
        return operand{*element};
    }
    if (const auto memory{TRY(memory_target(object, src))}) {
        return pointee_elem_place(*memory, object, index_ref, src);
    }

    // An element of a known value read at compile time is that element
    if (is_comptime() || types::holds_type_values(type_of(object))) {
        const auto global{object.as_opt<global_const>()};
        const auto known{global ? stdx::option<ip::index>{global->value}
                                : comptime_value(held_address(object))};
        const auto at{known ? comptime_value(TRY(resolve_value(index_ref, src))) : stdx::none};
        if (known && at) { return comptime_elem(*known, *at, src); }
    }

    // A runtime body folding a condition can't read a runtime local
    if (is_comptime() && gir_fn_ && (object.is<place>() || object.is<slot_value>())) {
        return comp_.needs_runtime(u_, src);
    }

    if (const auto memory{object.as_opt<comptime_place>()}) {
        // A runtime index reads the element from a copy of the whole value
        const auto at{TRY(resolve_value(index_ref, src))};
        if (gir_fn_ && !is_comptime() && !mutated && !comptime_value(at)) {
            const auto copy{TRY(comptime_copy(*memory, src))};
            return operand{TRY(elem_place(copy, index_ref, src))};
        }

        return comptime_elem_place(*memory, index_ref, src);
    }

    // An element of a global array at a known index is named at compile time to take its address
    if (const auto global{object.as_opt<global_ref>()}; global && is_comptime()) {
        if (const auto arr{global->type->get_data().as_opt<types::array>()}) {
            const auto at{TRY(resolve_value(index_ref, src))};
            const auto index{TRY(coerce_to(
                at, builtin(types::type_kind::USIZE), src, {.what = use_site::kind::STORE}))};
            const auto number{int_of(comp_.constants(), TRY(require_comptime(index, src)))};
            const auto small{number ? number->to_u128() : stdx::none};
            const auto len{TRY(known_length(arr->len))};
            if (!small || *small >= len) {
                return comp_.report(u_,
                                    src,
                                    sema::error::COMPTIME_EVALUATION_FAILED,
                                    fmt::format("index {} is out of bounds for length {}",
                                                number ? number->to_string() : "?",
                                                len));
            }
            auto path{global->path};
            path.emplace_back(static_cast<u64>(*small));
            return global_ref{global->symbol, &arr->underlying, std::move(path)};
        }
    }

    if (is_comptime()) {
        // Only an aggregate or a view has elements at all
        auto&      viewed{type_of(object)};
        const auto inner{types::pointee_of(viewed).value_or(viewed).get_kind()};
        if (inner != types::type_kind::ARRAY && inner != types::type_kind::SLICE &&
            inner != types::type_kind::VECTOR && viewed.get_kind() != types::type_kind::POINTER) {
            return iteration{*this}.unsliceable(viewed, src);
        }

        // An element of a value only the running program holds
        return comp_.needs_runtime(u_, src);
    }

    const auto object_place{TRY(address_of(object_ref, src))};
    const auto elem{TRY(elem_place(object_place, index_ref, src, mutated))};
    return operand{elem};
}

auto analyzer::local_constant_place(ref r, const operand& op, const source& src)
    -> result<stdx::option<place>> {
    const auto local{as_inst(r)};
    if (!local ||
        (mod().tag_of(*local) != tag::const_local && mod().tag_of(*local) != tag::capture)) {
        return stdx::none;
    }
    const auto known{comptime_value(op)};
    if (!known || comp_.constants().is_type(*known)) { return stdx::none; }

    // One that has no form as a global is built where it is used
    auto& type{type_of(op)};
    if (!types::is_value_type(type.get_kind()) || types::only_at_comptime(type) ||
        types::is_vector(type) || holds_types(type) || types::holds_mutable_field(type)) {
        return stdx::none;
    }
    // Heap memory it holds becomes globals too
    const auto kept{TRY(freeze_heap(*known, src))};
    if (holds_memory(comp_.constants(), kept) || comp::frames{comp_}.holds_comptime_frame(kept)) {
        return stdx::none;
    }
    return stdx::option<place>{global_place(comp_.local_constant_global(kept, type), type, false)};
}

auto analyzer::declared_global(ref r) const -> stdx::option<decl_id> {
    const auto inst{as_inst(r)};
    if (!inst || mod().tag_of(*inst) != tag::decl_val) { return stdx::none; }
    const decl_id decl{mod().data_of(*inst).un.aux};
    if (member_scope(decl) || impl_scope(decl)) { return stdx::none; }
    if (!comp_.has_storage(u_, decl)) { return stdx::none; }
    return decl;
}

auto analyzer::member_scope(decl_id decl) const -> stdx::option<nominal&> {
    const auto [home, at]{comp_.home_of(u_, decl)};
    const auto owner{home->uir->decl_at(at).owner};
    // A revised module's unit and its old one number their instructions apart
    const bool revised{home.get() != &u_ || comp_.is_revised(u_)};
    const auto declaring{[&](stdx::option<nominal&> from) -> stdx::option<nominal&> {
        for (auto s{from}; s; s = s->enclosing) {
            if (owner == s->inst && (!revised || s->owner == home)) { return *s; }
        }
        return stdx::none;
    }};
    if (const auto found{declaring(scope_)}) { return found; }

    // An interface's default method is scoped to its target, yet reads what surrounds the interface
    const auto iface{impl_ && impl_->interface ? comp_.nominal_of(*impl_->interface)
                                               : stdx::option<nominal&>{}};
    return iface ? declaring(iface->enclosing) : stdx::none;
}

auto analyzer::impl_scope(decl_id decl) const -> stdx::option<impl_instance&> {
    const auto [home, at]{comp_.home_of(u_, decl)};
    const auto owner{home->uir->decl_at(at).owner};
    const auto declares{[&](const impl_instance& applied) {
        return owner == applied.entry->inst && home == applied.entry->owner;
    }};
    if (impl_ && declares(*impl_)) { return *impl_; }
    for (auto s{scope_}; s; s = s->enclosing) {
        if (s->enclosing_impl && declares(*s->enclosing_impl)) { return *s->enclosing_impl; }
    }
    return stdx::none;
}

auto analyzer::noting_written_ref(result<operand> made) -> result<operand> {
    if (!made) { return made; }
    const auto value{made->as_opt<gir::value>()};
    const auto local{value ? value->data.as_opt<gir::local_id>() : stdx::none};
    if (local && local->is_temp()) { written_refs_.insert(local->get_index()); }
    return made;
}

auto analyzer::is_written_ref(const operand& op) const -> bool {
    const auto value{op.as_opt<gir::value>()};
    const auto local{value ? value->data.as_opt<gir::local_id>() : stdx::none};
    return local && local->is_temp() && written_refs_.contains(local->get_index());
}

auto analyzer::analyze_ref_of(inst_id inst, bool is_pointer) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  bits{rec.u32_field()};

    TRY(resolve(operand_ref, src));
    if ((bits & flags::POLY) != 0 && addresses_frame(inst_ref(inst))) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_POLY_MUTABILITY,
                            "`&mut?` needs a place reached through a `mut?` parameter, which is "
                            "where its mutability comes from");
    }
    if (!is_pointer) { TRY(check_ref_source(operand_ref, bits, src)); }
    return reference_to(operand_ref, bits, is_pointer, src);
}

auto analyzer::report_not_a_pointer(const source& src) -> stdx::err<stop> {
    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        "`@refFromPtr` takes a raw pointer, such as a `^T`; use `&` for a place");
}

// Whether `text` is one pair of parentheses and what is inside
[[nodiscard]] static auto is_parenthesized(std::string_view text) -> bool {
    if (!text.starts_with('(')) { return false; }
    usize depth{0};
    for (usize i{0}; i < text.size(); ++i) {
        if (text[i] == '(') { ++depth; }
        if (text[i] == ')' && --depth == 0) { return i + 1 == text.size(); }
    }
    return false;
}

auto analyzer::check_ref_source(ref place, u32 bits, const source& src) -> result<void> {
    const auto inst{as_inst(place)};
    const bool marked{(bits & flags::FROM_PTR) != 0};
    if (!inst || mod().tag_of(*inst) != tag::deref) { return {}; }
    const auto pointer{TRY(resolve(mod().data_of(*inst).un.operand, src))};
    const bool raw{type_of(pointer).get_kind() == types::type_kind::POINTER};
    if (marked) {
        if (!raw) { return report_not_a_pointer(src); }
        return {};
    }
    // `&mut? *p` takes its mutability from the function's own `mut?`, which a pointer hasn't got
    if (!raw || (bits & flags::POLY) != 0) { return {}; }

    // `&mut *(p + 1)` is `@refFromPtr(p + 1)`
    std::vector<diagnostic_fix> fixes;
    const auto                  span{comp_.span_of(u_, src)};
    const auto                  text{u_.source->source_between(span.start, span.end)};
    const auto                  star{text.find('*')};
    if (text.starts_with('&') && star != std::string_view::npos) {
        auto operand{text.substr(star + 1)};
        // The call's own parentheses replace those around the whole operand
        if (is_parenthesized(operand)) { operand = operand.substr(1, operand.size() - 2); }
        fixes.emplace_back<diagnostic_fix>(
            {.title = "Use `@refFromPtr`",
             .edits = {{.span = span, .replacement = fmt::format("@refFromPtr({})", operand)}},
             .applicability = fix_applicability::MACHINE});
    }
    return comp_.report(u_,
                        src,
                        sema::error::UNMARKED_REF_FROM_PTR,
                        "A reference made from a raw pointer is unchecked, so it is written "
                        "`@refFromPtr(p)`, which is as mutable as the pointer",
                        stdx::none,
                        std::move(fixes));
}

auto analyzer::addressed_local(ref operand_ref, const source& src) -> stdx::option<local_address> {
    std::vector<u64> path;
    auto             at{operand_ref};
    while (const auto inst{as_inst(at)}) {
        const auto kind{mod().tag_of(*inst)};
        if (kind == tag::let_value || kind == tag::const_local || kind == tag::alloc_mut) {
            std::ranges::reverse(path);
            return local_address{.binding = *inst, .path = std::move(path)};
        }
        // `^a[i]` addresses the element in place, and `^a.f` the field
        if (kind == tag::elem_val || kind == tag::elem_ptr) {
            ref object_ref{};
            ref index_ref{};
            if (kind == tag::elem_val) {
                const auto& d{mod().data_of(*inst)};
                object_ref = d.bin.lhs;
                index_ref  = d.bin.rhs;
            } else {
                auto rec{record(*inst)};
                object_ref = *rec.ref_field();
                index_ref  = *rec.ref_field();
            }
            const auto index{resolve(index_ref, src)};
            const auto known{index ? comptime_value(*index) : stdx::none};
            const auto value{known ? int_of(comp_.constants(), *known) : stdx::none};
            const auto step{value ? value->to_u128() : stdx::none};
            if (!step) { return stdx::none; }
            path.emplace_back(static_cast<u64>(*step));
            at = object_ref;
            continue;
        }
        if (kind == tag::field_val || kind == tag::field_ptr) {
            auto       rec{record(*inst)};
            const auto object_ref{*rec.ref_field()};
            const auto name{rec.str_field()};
            const auto object{resolve(object_ref, src)};
            if (!object) { return stdx::none; }
            const auto st{type_of(*object).get_data().as_opt<types::struct_t>()};
            if (!st) { return stdx::none; }
            const auto field{std::ranges::find(st->field_names, name)};
            if (field == st->field_names.end()) { return stdx::none; }
            path.emplace_back(static_cast<u64>(field - st->field_names.begin()));
            at = object_ref;
            continue;
        }
        return stdx::none;
    }
    return stdx::none;
}

auto analyzer::local_constant_address(ref           operand_ref,
                                      ip::index     known,
                                      types::type&  type,
                                      const source& src) -> result<stdx::option<operand>> {
    const auto local{addressed_local(operand_ref, src)};
    if (!local) { return stdx::none; }

    // A `let` has storage of its own at runtime, whose address a `const` can't hold
    if (mod().tag_of(local->binding) != tag::const_local) {
        if (!folding_local_ || folding_frame_ != frame_) { return stdx::none; }
        // One declared in the initializer itself exists while that is worked out
        const bool inside{std::ranges::any_of(
            gsl::span{running_}.subspan(std::min(folding_depth_, running_.size())),
            [&](const auto body) { return std::ranges::contains(body, local->binding); })};
        if (inside) { return stdx::none; }
        std::vector<diagnostic_fix> fixes;
        if (folding_local_) {
            constexpr std::string_view CONST{"const"};
            const auto                 start{comp_.location_of(u_, src_of(*folding_local_))};
            const source_span          keyword{start, {start.line, start.column + CONST.size()}};
            if (u_.source->source_between(keyword.start, keyword.end) == CONST) {
                fixes.emplace_back<diagnostic_fix>(
                    {.title         = "Declare it with 'let'",
                     .edits         = {{.span = keyword, .replacement = "let"}},
                     .applicability = fix_applicability::MACHINE});
            }
        }
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_NOT_FOLDABLE,
                            "A `const` is fixed at compile time, but this takes the address of a "
                            "runtime local, which only exists once the code runs",
                            stdx::none,
                            std::move(fixes));
    }

    // An address into a local `const` names the one global its whole value is kept in
    if (!gir_fn_) { return stdx::none; }
    const auto base{TRY(resolve(inst_ref(local->binding), src))};
    const auto value{comptime_value(base)};
    if (!value) { return stdx::none; }
    const auto symbol{comp_.local_constant_global(*value, type_of(base))};
    return stdx::option<operand>{comp_.constants().intern(
        ip::address_value{.symbol = std::string{symbol}, .pointee = {known}, .path = local->path},
        type)};
}

auto analyzer::writable_place(ref operand_ref, const operand& target, const source& src)
    -> result<bool> {
    const auto& type{type_of(target)};
    // A reference held is passed on, as writable as it already is
    if (type.get_kind() == types::type_kind::REFERENCE) { return !type.is_constant(); }
    if (target.is<comptime_place>()) { return true; }
    if (comptime_value(target) || is_comptime()) { return false; }
    return TRY(address_of(operand_ref, src)).is_mutable;
}

auto analyzer::addressed_operand(ref operand_ref, const source& src) -> result<operand> {
    const auto call{as_inst(operand_ref)};
    if (!is_comptime() || !call || mod().tag_of(*call) != tag::builtin) {
        return resolve(operand_ref, src);
    }
    auto rec{record(*call)};
    if (static_cast<syntax::builtin_t>(rec.u32_field()) != syntax::builtin_t::FIELD) {
        return resolve(operand_ref, src);
    }

    // `@field(x, name)` lowers as a read, so what is addressed is found as `x.name` finds it
    const auto args{rec.refs_field()};
    TRY(expect_arity(args, 2, src));
    const auto name{TRY(field_name_of(args[1], src))};
    const auto object{as_inst(args[0])};
    const bool loads{object && mod().tag_of(*object) == tag::load};
    return field_ptr(*call, loads ? mod().data_of(*object).un.operand : args[0], name, false, src);
}

auto analyzer::reborrowed_dyn(ref operand_ref, u32 bits, bool is_pointer, const source& src)
    -> result<stdx::option<operand>> {
    const auto inst{as_inst(operand_ref)};
    if (!is_comptime() || !inst || mod().tag_of(*inst) != tag::deref) {
        return stdx::option<operand>{};
    }
    const auto held{TRY(resolve_value(mod().data_of(*inst).un.operand, src))};
    const auto known{comptime_value(held)};
    auto&      from{type_of(held)};
    const auto pointee{types::pointee_of(from)};
    if (!known || comp_.constants().is_type(*known) || !pointee ||
        pointee->get_kind() != types::type_kind::DYN ||
        !known_is<ip::dyn_value>(comp_.constants(), *known)) {
        return stdx::option<operand>{};
    }
    // `@refFromPtr` is as mutable as what it is given
    const bool writes{(bits & flags::MUT) != 0 && (bits & flags::POLY) == 0 &&
                      ((bits & flags::LENIENT) == 0 || !from.is_constant())};
    // What can only be read is reported where any other is
    if (writes && from.is_constant()) { return stdx::option<operand>{}; }
    const auto mut{(bits & flags::POLY) != 0 ? types::mut::POLY
                   : writes                  ? types::mut::MUTABLE
                                             : types::mut::CONSTANT};
    auto&      ctx{comp_.ctx()};
    auto&      to{is_pointer ? ctx.get_pointer(mut, *pointee) : ctx.get_reference(mut, *pointee)};
    return stdx::option<operand>{operand{
        comp_.constants().intern(ip::value_data{comp_.constants().value_at(*known).data}, to)}};
}

auto analyzer::reference_to(ref operand_ref, u32 bits, bool is_pointer, const source& src)
    -> result<operand> {
    // `&*p` of a `dyn` pointer known at compile time is the same object
    if (const auto erased{TRY(reborrowed_dyn(operand_ref, bits, is_pointer, src))}) {
        return *erased;
    }
    // With no parameter left open, `&mut?` is as mutable as the place it is taken of
    const bool is_open{
        (bits & flags::POLY) != 0 &&
        (!fn_ || std::ranges::any_of(fn_->params, [](const auto& t) { return holds_poly(*t); }))};
    if ((bits & flags::POLY) != 0 && !is_open) {
        bits = (bits & ~flags::POLY) | flags::MUT | flags::LENIENT;
    }

    // `&mut?` takes the mutability of what it refers to, so it never requires a mutable place
    auto       target{TRY(addressed_operand(operand_ref, src))};
    const bool is_mut{
        (bits & flags::MUT) != 0 && (bits & flags::POLY) == 0 &&
        ((bits & flags::LENIENT) == 0 || TRY(writable_place(operand_ref, target, src)))};
    auto&      ctx{comp_.ctx()};
    const auto mut{(bits & flags::POLY) != 0 ? types::mut::POLY
                   : is_mut                  ? types::mut::MUTABLE
                                             : types::mut::CONSTANT};

    // An errdefer's `|&e|` or `|^e|` is the residual's own slot, kept in a slot of its own
    if (const auto residual{as_inst(operand_ref)};
        residual && !is_comptime() &&
        (mod().tag_of(*residual) == tag::failure_residual ||
         mod().tag_of(*residual) == tag::residual)) {
        if (const auto slot{target.as_opt<slot_value>()}) {
            auto&            alias_type{is_pointer ? ctx.get_slot_pointer(mut, *slot->type)
                                                   : ctx.get_reference(mut, *slot->type)};
            const gir::value alias{slot->address.data, alias_type};
            const auto       kept{spill(alias, alias_type, false)};
            return slot_value{.address = kept.address, .type = &alias_type};
        }
    }

    // `^T` of a type is the pointer type
    if (const auto index{comptime_value(target)}; index && comp_.constants().is_type(*index)) {
        auto& pointee{comp_.constants().type_at(*index)};
        return interned_type(is_pointer ? ctx.get_pointer(mut, pointee)
                                        : ctx.get_reference(mut, pointee));
    }

    // A reference already aliases its referent, at compile time as at runtime
    if (!is_pointer && type_of(target).get_kind() == types::type_kind::REFERENCE) {
        // `for (s) |x| .await` over a borrowed stream passes the borrow on
        if ((bits & flags::REBORROW) != 0 && (!is_mut || !type_of(target).is_constant())) {
            return resolve_value(operand_ref, src);
        }
        // A body made for many types takes one of an `x` that is a reference in some of them
        if (!is_made_for_types()) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_REFERENCE_TO_REFERENCE,
                                "Cannot take a reference to an already-reference-typed value; pass "
                                "it directly to alias the same referent");
        }
    }

    // A global's address is a constant
    if (const auto global{target.as_opt<global_ref>()}; global && is_comptime()) {
        auto& pointee{*global->type};
        auto& address_type{is_pointer ? ctx.get_pointer(mut, pointee)
                                      : ctx.get_reference(mut, pointee)};
        return comp_.constants().intern(ip::address_value{.symbol  = std::string{global->symbol},
                                                          .pointee = {},
                                                          .path    = global->path},
                                        address_type);
    }

    // `&.{ ... }` is an array backing the slice it is used as, whose elements are constant
    if (const auto init{target.as_opt<anon_init>()}) {
        if (is_pointer) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "a slice literal is written `&.{ ... }`; `^` would take a raw "
                                "pointer to a temporary");
        }
        if (is_mut) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "the elements of `&.{ ... }` are constant, so it has no `&mut`; "
                                "give it a `let mut` array to slice");
        }
        return slice_literal{init->inst};
    }

    // `^r` of a compile-time reference is the address it already holds, as at runtime
    if (auto& ref_type{type_of(target)};
        is_pointer && is_comptime() && ref_type.get_kind() == types::type_kind::REFERENCE) {
        const auto memory{target.as_opt<comptime_place>()};
        const auto held{memory ? comptime_value(load_comptime(*memory)) : comptime_value(target)};
        if (held) {
            if (is_mut && ref_type.get_key().get_mut() != types::mut::MUTABLE) {
                return comp_.report(u_,
                                    src,
                                    sema::error::ASSIGNMENT_TO_CONST,
                                    std::string{messages::MUTABLE_ADDRESS_OF_IMMUTABLE});
            }
            auto& pointee{ref_type.get_data().as<types::reference>().underlying};
            auto& pool{comp_.constants()};
            return operand{pool.intern(ip::value_data{pool.value_at(*held).data},
                                       ctx.get_pointer(mut, pointee))};
        }
    }

    // An address of compile-time memory names it, so writes through it reach the memory
    if (const auto memory{target.as_opt<comptime_place>()}; memory && is_comptime()) {
        auto& pointee{type_of(target)};
        auto& address_type{is_pointer ? ctx.get_slot_pointer(mut, pointee)
                                      : ctx.get_reference(mut, pointee)};
        return operand{memory_address(*memory, address_type)};
    }

    // Runtime code can't address compile-time memory, which has no storage
    if (target.is<comptime_place>() && !is_comptime()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ADDRESS_OF,
                            fmt::format("Cannot take {} a `comptime let mut`; it has no storage",
                                        is_pointer ? "the address of" : "a reference to"));
    }

    // A function's address at compile time is the function, which a `^fn` holds as its value
    if (target.is<function_ref>() && !is_mut && (is_comptime() || is_pointer)) { return target; }

    // `&f` of a function item borrows a copy of its code address
    if (const auto fn{target.as_opt<function_ref>()}; fn && !is_mut && !is_comptime()) {
        auto&      thin{*fn->fn->type};
        const auto code{TRY(as_runtime(target, src))};
        const auto slot{spill(code, thin, false)};
        auto&      ref_type{is_pointer ? ctx.get_pointer(mut, thin) : ctx.get_reference(mut, thin)};
        const gir::value address{builder_.emit_address_of(slot.address, ref_type), ref_type};
        return operand{address};
    }

    // A known value's address at compile time holds the value, which nothing may write through
    if (const auto known{comptime_value(target)}; known && is_comptime() && !is_mut) {
        auto& pointee{type_of(target)};
        auto& address_type{is_pointer ? ctx.get_pointer(mut, pointee)
                                      : ctx.get_reference(mut, pointee)};
        // A module constant's address names its global too, which runtime code reads
        std::string symbol;
        if (const auto decl{declared_global(operand_ref)}) {
            symbol = TRY(global_symbol(*decl, src));
        } else if (const auto inst{as_inst(operand_ref)}) {
            if (const auto found{addressed_globals_.find(*inst)};
                found != addressed_globals_.end()) {
                symbol = found->second;
            }
        }

        if (symbol.empty()) {
            if (const auto element{
                    TRY(addresses{*this}.global_element_address(operand_ref, address_type, src))}) {
                return *element;
            }
            if (auto local{TRY(local_constant_address(operand_ref, *known, address_type, src))}) {
                return std::move(*local);
            }
        }
        return comp_.constants().intern(
            ip::address_value{.symbol = std::move(symbol), .pointee = {*known}}, address_type);
    }

    // A runtime place has no address until the code runs
    if (is_comptime() && (target.is<place>() || target.is<slot_value>() ||
                          target.is<global_ref>() || target.is<gir::value>())) {
        return comp_.needs_runtime(u_, src);
    }

    if (target.is<anon_init>()) { return untyped_address(src); }
    if (is_comptime() && is_mut && comptime_value(target)) {
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            std::string{messages::MUTABLE_ADDRESS_OF_IMMUTABLE});
    }
    if (is_comptime()) {
        return comp_.report(
            u_, src, sema::error::TYPE_MISMATCH, "This has no storage, so it has no address");
    }

    auto& target_type{type_of(target)};
    if (target_type.is_poison()) { return stdx::err{stop::POISON}; }
    // `^r` of a reference is the address it already holds
    if (target_type.get_kind() == types::type_kind::REFERENCE && is_pointer) {
        const auto& ref{target_type.get_data().as<types::reference>()};
        if (is_mut && target_type.get_key().get_mut() != types::mut::MUTABLE) {
            return comp_.report(u_,
                                src,
                                sema::error::ASSIGNMENT_TO_CONST,
                                std::string{messages::MUTABLE_ADDRESS_OF_IMMUTABLE});
        }

        const auto field{target.as_opt<place>()};
        const auto held{field ? TRY(read(*field, src)) : TRY(as_runtime(target, src))};
        auto&      pointer_type{ctx.get_slot_pointer(mut, ref.underlying)};
        return gir::value{held.data, pointer_type};
    }

    // Only a mutable address of a function is left, and its code can't be written
    if (target.is<function_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            fmt::format("A function can't be written through; take `{}` without "
                                        "`mut`",
                                        is_pointer ? "^f" : "&f"));
    }

    // What is known at compile time is kept with the program, but for what a `let` gives a place
    const auto local{addressed_local(operand_ref, src)};
    const bool has_place{local && mod().tag_of(local->binding) != tag::const_local};
    const auto inst{as_inst(operand_ref)};
    const bool global{declared_global(operand_ref) || (inst && addressed_globals_.contains(*inst))};
    if (target.is<ip::index>() && !is_mut && !has_place && !global) {
        const auto typed{TRY(concrete(target, src))};
        const auto known{comptime_value(typed)};
        auto&      pointee{type_of(typed)};
        if (known && !types::is_comptime_numeric(pointee.get_kind()) &&
            pointee.get_kind() != types::type_kind::VOID_) {
            auto& address_type{is_pointer ? ctx.get_pointer(mut, pointee)
                                          : ctx.get_reference(mut, pointee)};
            return comp_.constants().intern(ip::address_value{.symbol = {}, .pointee = {*known}},
                                            address_type);
        }
    }

    const auto slot{TRY(address_of(operand_ref, src))};
    if (slot.lane) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_VECTOR_LANE_ADDRESS,
                            fmt::format("cannot take {} a vector lane; read it into a local first",
                                        is_pointer ? "the address of" : "a reference to"));
    }

    if (mut != types::mut::CONSTANT && slot.ranged) {
        return comp_.report(u_,
                            src,
                            sema::error::EXCLUDED_FIELD_ADDRESS,
                            fmt::format("cannot take a mutable {} field '{}', which excludes some "
                                        "values; assign the field instead",
                                        is_pointer ? "address of" : "reference to",
                                        slot.ranged->name));
    }

    if (slot.packed) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_PACKED_FIELD_ADDRESS,
                            fmt::format("cannot take {} a field of a 'packed struct'; copy it into "
                                        "a local first",
                                        is_pointer ? "the address of" : "a reference to"));
    }

    // An unplaced value lives only for its expression unless a binding gives it a name
    const auto named_inst{as_inst(operand_ref)};
    const bool named{named_inst && is_binding(mod().tag_of(*named_inst))};
    const bool temporary{!named && !target.is<place>() && !target.is<slot_value>() &&
                         !target.is<global_ref>()};
    if (is_mut && !slot.is_mutable && temporary) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_RVALUE_CAPTURE,
                            fmt::format("Cannot take a mutable {} to a temporary value",
                                        is_pointer ? "pointer" : "reference"));
    }

    if (is_mut && !slot.is_mutable) {
        // `^mut a[i]` of an immutable element is an error, just like `a[i] = v`
        const auto target_inst{as_inst(operand_ref)};
        const bool element{target_inst && mod().tag_of(*target_inst) == tag::elem_ptr};
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            std::string{element ? messages::MUTABLE_ADDRESS_OF_ELEMENT
                                                : messages::MUTABLE_ADDRESS_OF_IMMUTABLE});
    }

    auto& pointee{*slot.pointee};
    auto& result_type{is_pointer ? ctx.get_slot_pointer(mut, pointee)
                                 : ctx.get_reference(mut, pointee)};
    return gir::value{builder_.emit_address_of(slot.address, result_type), result_type};
}

auto analyzer::pointer_place(const operand& ptr, const source& src) -> result<place> {
    if (ptr.is<cast_ref>()) { DISCARD(TRY(concrete(ptr, src))); }
    auto& type{type_of(ptr)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    const auto referent{types::pointee_of(type)};
    if (!referent) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("Cannot dereference a value of type '{}'",
                                        comp_.ctx().type_display_name(type)));
    }

    // The address is typed by what it points at, which a field's offset is computed into
    const auto value{TRY(as_runtime(ptr, src))};
    TRY(check_not_null(value, src));
    const auto aligned{type.get_data().as_opt<types::pointer>()};
    return place{.address    = gir::value{value.data, *referent},
                 .pointee    = referent.get(),
                 .is_mutable = writable_through(type),
                 .alignment  = aligned ? aligned->alignment : stdx::none};
}

auto analyzer::comptime_deref(const operand& ptr, const source& src)
    -> result<stdx::option<operand>> {
    auto&      pool{comp_.constants()};
    auto&      type{type_of(ptr)};
    const auto known{comptime_value(ptr)};

    // `*s` of a known slice is the array of its elements
    if (const auto slice{type.get_data().as_opt<types::slice>()}) {
        std::vector<stdx::option<ip::index>> elements;
        if (const auto view{TRY(view_of(ptr, src))}) {
            for (u64 i{0}; i < view->len; ++i) {
                elements.emplace_back(
                    comptime_value(load_comptime(heap_bytes{*this}.view_element(*view, i))));
            }
        } else if (!known) {
            return stdx::none;
        } else if (const auto text{known_as<std::string>(pool, *known)}) {
            const std::string bytes{*text};
            for (const char c : bytes) {
                elements.emplace_back(pool.intern(u64{static_cast<u8>(c)}, slice->underlying));
            }
        } else if (const auto agg{known_as<ip::aggregate_value>(pool, *known)}) {
            elements = agg->elements;
        } else {
            return stdx::none;
        }

        auto& array{
            comp_.ctx().get_array(types::mut::CONSTANT, false, elements.size(), slice->underlying)};
        return operand{pool.intern(ip::aggregate_value{std::move(elements)}, array)};
    }

    // An `undefined` pointer reads an `undefined` value
    const auto pointee{types::pointee_of(type)};
    if (const auto address{known && !pool.is_type(*known)
                               ? known_as<ip::address_value>(pool, *known)
                               : stdx::none};
        address && pointee) {
        if (const auto read{TRY(addresses{*this}.read_address(*address, *pointee, src))}) {
            return operand{*read};
        }
    }
    if (known && pointee && !pool.is_type(*known) && known_is<ip::undefined_value>(pool, *known)) {
        return operand{pool.intern(ip::undefined_value{}, *pointee)};
    }

    return stdx::none;
}

auto analyzer::read_through_pointer(const operand& ptr, const source& src) -> result<operand> {
    if (const auto memory{TRY(memory_place(ptr, src))}) { return load_comptime(*memory); }
    if (is_comptime()) {
        if (const auto referent{TRY(comptime_referent(ptr, src))}) { return operand{*referent}; }
        if (const auto value{TRY(comptime_deref(ptr, src))}) { return *value; }
        return comp_.needs_runtime(u_, src);
    }
    return operand{TRY(read(TRY(pointer_place(ptr, src)), src))};
}

auto analyzer::analyze_deref(inst_id inst) -> result<operand> {
    const auto& d{mod().data_of(inst)};
    const auto& src{src_of(inst)};
    auto        ptr{TRY(resolve_value(d.un.operand, src))};
    const bool  as_place{(d.un.aux & flags::DEREF_PLACE) != 0};
    // `^*r` only names where an opaque lies, which reading it would need a size for
    if (const auto pointee{types::pointee_of(type_of(ptr))}; pointee && !as_place) {
        TRY(type_checks{*this}.check_sized(*pointee, "read or written through a pointer", src));
    }

    // A `^fn` constant holds its function, which it dereferences to
    if (const auto index{comptime_value(ptr)}; index && !as_place && comp_.plain_function(*index)) {
        return ptr;
    }

    // A compile-time address reads or writes the memory it names
    if (const auto memory{TRY(memory_place(ptr, src))}) {
        TRY(heap_bytes{*this}.check_in_bounds(*memory, src));
        if (as_place) { return operand{*memory}; }

        // A slice read through a pointer cast to or from its sentinel form takes that form
        auto       loaded{load_comptime(*memory)};
        auto&      pointee{*types::pointee_of(type_of(ptr))};
        const auto known{comptime_value(loaded)};
        const auto want{pointee.get_data().as_opt<types::slice>()};
        const auto have{type_of(loaded).get_data().as_opt<types::slice>()};
        if (known && !comp_.constants().is_type(*known) && want && have &&
            want->null_terminated != have->null_terminated) {
            auto& pool{comp_.constants()};
            return operand{pool.intern(ip::value_data{pool.value_at(*known).data}, pointee)};
        }
        return loaded;
    }

    // A known address holds a value nothing writes through, so its place reads as the value
    if (const auto referent{TRY(comptime_referent(ptr, src))}; referent && is_comptime()) {
        // The value of a global is still addressed at it, so `^*p` is `p`
        const auto index{comptime_value(ptr)};
        const auto address{index
                               ? comp_.constants().value_at(*index).data.as_opt<ip::address_value>()
                               : stdx::none};
        if (address && !address->symbol.empty() && address->path.empty() && !address->len) {
            addressed_globals_.insert_or_assign(inst, comp_.lasting_name(address->symbol));
        }
        return *referent;
    }

    if (is_comptime() && !as_place) {
        if (const auto value{TRY(comptime_deref(ptr, src))}) { return *value; }
    }

    // `&*d` of a `dyn` is what a place of one is for, which `reborrowed_dyn` reads from `d`
    if (const auto known{as_place && is_comptime() ? comptime_value(ptr) : stdx::none};
        known && known_is<ip::dyn_value>(comp_.constants(), *known)) {
        return ptr;
    }

    // An address of storage only the running program has, or one made from an integer
    if (is_comptime()) { return comp_.needs_runtime(u_, src); }
    const auto& type{type_of(ptr)};
    if (type.get_kind() == types::type_kind::SLICE) {
        return deref_slice(d.un.operand, ptr, as_place, src);
    }

    // `*p` of a `^fn` is the callable it holds, which a call goes through
    if (types::is_nullable_fn(type)) {
        if (as_place) {
            return comp_.report(u_,
                                src,
                                sema::error::ASSIGNMENT_TO_CONST,
                                "A `^fn` points at code, which can't be written; assign the `^fn` "
                                "itself to call something else");
        }
        auto&      callable{*types::pointee_of(type)};
        const auto held{TRY(as_runtime(ptr, src))};
        TRY(check_not_null(held, src));
        return operand{gir::value{held.data, callable}};
    }

    auto target{TRY(pointer_place(ptr, src))};
    if (as_place) { return target; }
    // An aggregate is read where it lies, so a field or element of it is addressed in place
    if (types::is_structural(target.pointee->get_kind())) {
        return slot_value{
            .address = target.address, .type = target.pointee, .is_mutable = target.is_mutable};
    }

    return operand{load(target)};
}

auto analyzer::deref_slice(ref operand_ref, const operand& slice, bool as_place, const source& src)
    -> result<operand> {
    // `*s[a..b]` is the array the range's known length spans, also through a `let` of it
    auto inst{as_inst(operand_ref)};
    while (inst && mod().tag_of(*inst) == tag::let_value) {
        auto binding{record(*inst)};
        binding.skip_str();
        DISCARD(binding.ref_field());
        inst = as_inst(*binding.ref_field());
    }
    if (!inst || mod().tag_of(*inst) != tag::slice) {
        return comp_.report(u_,
                            src,
                            sema::error::UNKNOWN_SLICE_LENGTH,
                            "Cannot dereference a slice whose length is not known at compile "
                            "time; slice it with constant bounds first (e.g. `s[i..][0..n]`)");
    }

    auto       rec{record(*inst)};
    const auto object_ref{*rec.ref_field()};
    const auto lo_ref{rec.ref_field()};
    const auto hi_ref{rec.ref_field()};
    const bool inclusive{(rec.u32_field() & flags::INCLUSIVE) != 0};
    const auto known_bound{[&](stdx::option<ref> r) -> stdx::option<i128> {
        if (!r) { return i128{0}; }
        const auto bound{resolve(*r, src)};
        const auto index{bound ? comptime_value(*bound) : stdx::option<ip::index>{}};
        const auto exact{index ? int_of(comp_.constants(), *index) : stdx::none};
        return exact ? exact->to_i128() : stdx::none;
    }};
    // An open end is the end of the array sliced
    const auto open_end{[&] -> stdx::option<i128> {
        const auto object{resolve(object_ref, src)};
        if (!object) { return stdx::none; }
        auto&      type{type_of(*object)};
        const auto arr{types::pointee_of(type).value_or(type).get_data().as_opt<types::array>()};
        if (!arr) { return stdx::none; }
        return arr->len.known().transform([](usize len) { return static_cast<i128>(len); });
    }};
    const auto lo{known_bound(lo_ref)};
    const auto hi{hi_ref ? known_bound(hi_ref) : open_end()};
    if (!lo || !hi || *hi + (inclusive ? 1 : 0) < *lo) {
        return comp_.report(u_,
                            src,
                            sema::error::UNKNOWN_SLICE_LENGTH,
                            "Cannot dereference a slice whose length is not known at compile "
                            "time; slice it with constant bounds first (e.g. `s[i..][0..n]`)");
    }

    auto&       ctx{comp_.ctx()};
    auto&       slice_type{type_of(slice)};
    const auto& s{slice_type.get_data().as<types::slice>()};
    const auto  mut{slice_type.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE};
    const auto  len{static_cast<u64>(*hi + (inclusive ? 1 : 0) - *lo)};
    auto&       array{ctx.get_array(mut, false, static_cast<usize>(len), s.underlying)};
    auto&       array_ptr{ctx.get_pointer(mut, array)};

    // The slice is spilled and its pointer read as the array's address
    const auto slot{spill(TRY(as_runtime(slice, src)), slice_type, false).address};
    const auto ptr_at{
        builder_.emit_get_element_ptr(slot, {usize_constant(SLICE_PTR_FIELD)}, array_ptr)};
    const gir::value address{builder_.emit_load(gir::value{ptr_at, array_ptr}, array_ptr),
                             array_ptr};
    place target{.address = address, .pointee = &array, .is_mutable = mut == types::mut::MUTABLE};
    if (as_place) { return target; }
    return slot_value{.address = address, .type = &array, .is_mutable = target.is_mutable};
}

auto analyzer::operand_address(const operand& op, const source& src) -> result<place> {
    TRY(require_runtime(src));
    if (const auto s{op.as_opt<slot_value>()}) {
        return place{.address = s->address, .pointee = s->type, .is_mutable = s->is_mutable};
    }

    if (const auto p{op.as_opt<place>()}) { return settle(*p); }
    if (const auto g{op.as_opt<global_ref>()}) { return live_global_place(*g); }
    if (const auto g{op.as_opt<global_const>()}) {
        return global_place(g->symbol, *g->type, false);
    }

    // A named value keeps the slot it is spilled to
    if (const auto v{op.as_opt<gir::value>()}) {
        stdx::option<inst_id> binding;
        for (const auto& [inst, value] : values_) {
            const auto bound{value.as_opt<gir::value>()};
            const auto t{mod().tag_of(inst)};
            if (bound && *bound == *v && (is_binding(t) || t == tag::load)) {
                binding = inst;
                break;
            }
        }

        if (binding) { return address_of(inst_ref(*binding), src); }
    }

    if (const auto built{TRY(entry_aggregate(op, src))}) { return *built; }
    const auto value{TRY(as_runtime(op, src))};
    return spill(value, *value.type, false);
}

auto analyzer::entry_aggregate(const operand& op, const source& src)
    -> result<stdx::option<place>> {
    const auto known{op.as_opt<ip::index>()};
    if (!known || !gir_fn_ || is_comptime() || comp_.constants().is_type(*known) ||
        !known_is<ip::aggregate_value>(comp_.constants(), *known)) {
        return stdx::none;
    }

    if (const auto found{entry_built_.find(*known)}; found != entry_built_.end()) {
        return found->second;
    }

    auto&      current{*builder_.get_segment()};
    const bool splicing{builder_.is_splicing()};
    builder_.set_segment(*gir_fn_->get_segment(gir::segment_id{0}));
    builder_.set_splice(true);
    const auto restore{gsl::finally([&] {
        builder_.set_segment(current);
        builder_.set_splice(splicing);
    })};
    const auto value{TRY(as_runtime(op, src))};
    auto       built{spill(value, *value.type, false)};
    if (!scratch_) { entry_built_.insert_or_assign(*known, built); }
    return built;
}

auto analyzer::comptime_field(ip::index object, std::string_view name, const source& src)
    -> result<operand> {
    auto&       pool{comp_.constants()};
    const auto& value{pool.value_at(object)};
    auto&       type{value.type.value_or(builtin(types::type_kind::VOID_))};
    if (const auto arr{type.get_data().as_opt<types::array>()}; arr && name == "len") {
        return length_value(arr->len);
    }

    if (const auto text{value.data.as_opt<std::string>()};
        text && type.get_kind() == types::type_kind::SLICE && name == "len") {
        return pool.intern(u64{text->size()}, builtin(types::type_kind::USIZE));
    }

    if (const auto agg{value.data.as_opt<ip::aggregate_value>()};
        agg && type.get_kind() == types::type_kind::SLICE && name == "len") {
        return pool.intern(u64{agg->elements.size()}, builtin(types::type_kind::USIZE));
    }

    // Slices stored by address or viewing comptime memory carry their length
    if (type.get_kind() == types::type_kind::SLICE) {
        const auto address{value.data.as_opt<ip::address_value>()};
        const auto memory{value.data.as_opt<ip::memory_value>()};
        if (name == "len" && address && address->len) {
            return pool.intern(u64{*address->len}, builtin(types::type_kind::USIZE));
        }
        if (name == "len" && memory) {
            return pool.intern(u64{memory->len}, builtin(types::type_kind::USIZE));
        }
        if (name == "ptr" && address && address->len) {
            auto& ptr_type{
                comp_.ctx().get_slot_pointer(type.get_key().get_mut(), *element_type_of(type))};
            auto bare{*address};
            bare.len.reset();
            return pool.intern(std::move(bare), ptr_type);
        }
    }

    // A name a `@[flatten]` field brings in is read from that field's value
    if (value.data.is<ip::aggregate_value>() || value.data.is<ip::union_value>()) {
        TRY(comp_.require_fields(u_, src, type));
        if (const auto hop{TRY(promoted_hop(type, name, src))}) {
            const auto through{TRY(comptime_field(object, field_name_at(type, *hop), src))};
            const auto known{comptime_value(through)};
            if (!known) { return comp_.needs_runtime(u_, src); }
            return comptime_field(*known, name, src);
        }
    }

    if (const auto agg{value.data.as_opt<ip::aggregate_value>()};
        agg && type.get_kind() == types::type_kind::STRUCT) {
        const auto index{TRY(field_index(type, name, src))};
        const auto element{agg->elements[index]};
        auto&      field_type{type.get_data().as<types::struct_t>().type_at(index)};
        if (!element) { return pool.intern(ip::undefined_value{}, field_type); }
        return *element;
    }

    if (const auto un{value.data.as_opt<ip::union_value>()}) {
        const auto  index{TRY(field_index(type, name, src))};
        const auto& ut{type.get_data().as<types::union_t>()};

        // A packed union's fields share its bits, so any of them reads them
        if (un->active_field != name && ut.is_bit_packed() && !un->payload.empty()) {
            const auto  active{std::ranges::find(ut.field_names, un->active_field)};
            const auto& active_type{
                ut.type_at(static_cast<usize>(active - ut.field_names.begin()))};
            const auto payload{un->payload.front()};
            const auto bits{TRY(bits_of(payload, active_type, src))};
            auto&      field_type{ut.type_at(index)};
            const auto width{types::packed_field_bits(field_type, comp_.ptr_bits()).value_or(0)};
            return TRY(value_of_bits(wrap_int(bits, width, false), field_type, src));
        }

        // An untagged union's fields share its bytes
        if (un->active_field != name && ut.is_untagged && !un->payload.empty()) {
            const auto  active{std::ranges::find(ut.field_names, un->active_field)};
            const auto& active_type{
                ut.type_at(static_cast<usize>(active - ut.field_names.begin()))};
            auto& field_type{ut.type_at(index)};

            // One of the same size reads them as its own type
            const auto layout{comp_.ctx().target_info.layout};
            if (gir::size_of(active_type, layout) == gir::size_of(field_type, layout)) {
                const auto bits{TRY(bits_of(un->payload.front(), active_type, src))};
                return TRY(value_of_bits(bits, field_type, src));
            }
        }

        if (un->active_field != name) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                gir::checks::inactive_field(name));
        }

        auto& field_type{type.get_data().as<types::union_t>().type_at(index)};
        if (un->payload.empty()) { return pool.intern(ip::void_value{}, field_type); }
        return un->payload.front();
    }

    // A known slice's or array's address holds its elements, so equal ones share one
    const bool sequence{type.get_kind() == types::type_kind::SLICE ||
                        type.get_kind() == types::type_kind::ARRAY};
    if (const auto elem{sequence ? element_type_of(type) : stdx::none}; elem && name == "ptr") {
        // A slice's pointer has the slice's mutability, whatever value it holds
        const auto mut{type.get_kind() == types::type_kind::SLICE ? type.get_key().get_mut()
                                                                  : types::mut::CONSTANT};
        auto&      ptr_type{comp_.ctx().get_slot_pointer(mut, *elem)};
        // A sequence the check of a generic's body doesn't know points where it can't say either
        if (value.data.is<ip::undefined_value>()) {
            return pool.intern(ip::undefined_value{}, ptr_type);
        }

        std::vector<ip::index> pointee;
        if (const auto text{value.data.as_opt<std::string>()}) {
            const std::string bytes{*text};
            for (const char c : bytes) {
                pointee.emplace_back(pool.intern(u64{static_cast<u8>(c)}, *elem));
            }
        } else if (const auto agg{value.data.as_opt<ip::aggregate_value>()}) {
            // An empty sequence has nothing to point at, so its address is non-null and aligned
            if (agg->elements.empty()) {
                const bool sized{!types::is_comptime_numeric(elem->get_kind()) &&
                                 !types::holds_type_values(*elem)};
                const auto align{sized ? TRY(effective_alignment(*elem, stdx::none, src))
                                       : types::make_alignment(1)};
                return pool.intern(types::to_bytes(align), ptr_type);
            }

            for (const auto element : agg->elements) {
                if (!element) {
                    pointee.emplace_back(pool.intern(ip::undefined_value{}, *elem));
                    continue;
                }
                pointee.emplace_back(*element);
            }
        }

        // A sentinel sequence's terminator lies after its last element, where C reads on to
        const auto arr{type.get_data().as_opt<types::array>()};
        const auto slice{type.get_data().as_opt<types::slice>()};
        if ((arr && arr->null_terminated) || (slice && slice->null_terminated)) {
            pointee.emplace_back(pool.intern(u64{0}, *elem));
        }

        return pool.intern(ip::address_value{.symbol = {}, .pointee = std::move(pointee)},
                           ptr_type);
    }

    // Only an aggregate or what a pointer reaches has fields
    const auto kind{type.get_kind()};
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION &&
        kind != types::type_kind::POINTER && kind != types::type_kind::REFERENCE) {
        return no_field(type, name, src);
    }
    // A known address reads the field from the first value it knows, which is what it points at
    if (const auto address{value.data.as_opt<ip::address_value>()};
        address && !address->pointee.empty()) {
        const auto pointee{address->pointee.front()};
        const auto pointed{types::pointee_of(type)};
        const bool single{address->pointee.size() == 1};
        if (single || (pointed && types::is_same_unqualified(
                                      *comp_.constants().value_at(pointee).type, *pointed))) {
            return comptime_field(pointee, name, src);
        }
    }
    return comp_.needs_runtime(u_, src);
}

auto analyzer::untyped_address(const source& src) -> stdx::err<stop> {
    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        "an untyped `.{ ... }` has no address; give it a type first");
}

auto analyzer::no_field(types::type& type, std::string_view name, const source& src)
    -> stdx::err<stop> {
    const auto& ctx{comp_.ctx()};
    if (const auto en{type.get_data().as_opt<types::enum_t>()};
        en && std::ranges::contains(en->variant_names, name)) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' is a variant of '{}', not a member of a value of it; write '.{}' or "
                        "'{}.{}'",
                        name,
                        ctx.type_display_name(type),
                        name,
                        ctx.type_display_name(type),
                        name));
    }

    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        fmt::format("A value of type '{}' has no field named '{}'",
                                    ctx.type_display_name(type),
                                    name));
}

auto analyzer::not_a_method(types::type& owner, std::string_view name, const source& src)
    -> stdx::err<stop> {
    const auto shown{comp_.ctx().type_display_name(owner)};
    return comp_.report(
        u_,
        src,
        sema::error::NOT_A_METHOD,
        fmt::format(
            "'{}.{}' takes no `self`, so call it as '{}.{}(...)'", shown, name, shown, name));
}

auto element_type_of(types::type& t) -> stdx::option<types::type&> {
    if (const auto arr{t.get_data().as_opt<types::array>()}) { return arr->underlying; }
    if (const auto slice{t.get_data().as_opt<types::slice>()}) { return slice->underlying; }
    if (const auto vec{types::vector_of(t)}) { return vec->underlying; }
    return stdx::none;
}

auto analyzer::pack_elem(pack_ref pack, ref at_ref, const source& src) -> result<operand> {
    const auto at{comptime_value(TRY(resolve_value(at_ref, src)))};
    const auto exact{at ? int_of(comp_.constants(), *at) : stdx::none};
    const auto small{exact ? exact->to_i128() : stdx::none};
    const auto name{iteration{*this}.indexed_pack_name(src)};
    if (!small) {
        return comp_.report(u_,
                            src,
                            sema::error::PACK_INDEX_NOT_CONST,
                            fmt::format("'{}[k]' requires a compile-time constant index", name));
    }

    const auto& elements{packs_[pack.index]};
    if (*small < 0 || *small >= static_cast<i128>(elements.size())) {
        return comp_.report(u_,
                            src,
                            sema::error::PACK_INDEX_OUT_OF_RANGE,
                            fmt::format("pack index {} out of range for '{}' (len {})",
                                        static_cast<i64>(*small),
                                        name,
                                        elements.size()));
    }

    // A runtime value read out of a pack is copied through a slot of its own
    const auto& element{elements[static_cast<usize>(*small)]};
    const auto  value{element.as_opt<gir::value>()};
    if (!value || is_comptime()) { return element; }
    auto&      type{*value->type};
    const auto slot{builder_.emit_alloca(type)};
    builder_.emit_store(gir::value{slot, type}, *value);
    return operand{gir::value{builder_.emit_load(gir::value{slot, type}, type), type}};
}

auto analyzer::comptime_elem(ip::index object, ip::index at, const source& src) -> result<operand> {
    auto& pool{comp_.constants()};
    if (pool.is_type(object)) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_USED_AS_VALUE,
                            fmt::format("'{}' is a type, not a value to index",
                                        comp_.ctx().type_display_name(pool.type_at(object))));
    }
    if (pool.is_type(at)) {
        const auto quiet{without_origin_hint()};
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("An index must be an integer; found the type '{}'",
                                        comp_.ctx().type_display_name(pool.type_at(at))));
    }

    const auto& value{pool.value_at(object)};
    const auto  agg{value.data.as_opt<ip::aggregate_value>()};
    const auto  text{value.data.as_opt<std::string>()};
    const auto  index{int_of(pool, at)};
    const auto  elem_type{value.type ? element_type_of(*value.type) : stdx::none};

    // A known address of a sequence's elements, like a known slice's `.ptr`, reads one of them
    const auto address{value.data.as_opt<ip::address_value>()};
    const auto pointee{value.type ? types::pointee_of(*value.type) : stdx::none};
    const bool slice{value.type && value.type->get_kind() == types::type_kind::SLICE};
    if (address && (pointee || slice) && index) {
        // Only the running program knows what a `let mut` global holds
        if (address->pointee.empty()) { return comp_.needs_runtime(u_, src); }

        // A reference to an array or a slice indexes what it refers to
        if (value.type->get_kind() == types::type_kind::REFERENCE &&
            (pointee->get_kind() == types::type_kind::ARRAY ||
             pointee->get_kind() == types::type_kind::SLICE)) {
            return comptime_elem(address->pointee.front(), at, src);
        }

        const auto small{index->to_i128()};
        if (!small || *small < 0 || *small >= static_cast<i128>(address->pointee.size())) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                std::string{gir::checks::INDEX_OUT_OF_BOUNDS});
        }
        return address->pointee[static_cast<usize>(*small)];
    }

    if ((!agg && !text) || !index || !elem_type) {
        const bool indexable{value.type && (element_type_of(*value.type) ||
                                            value.type->get_kind() == types::type_kind::POINTER)};
        if (!indexable && value.type) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("Can only index slices, arrays, and pointers; found '{}'{}",
                            comp_.ctx().type_display_name(*value.type),
                            indexables{*this}.hint_for(*value.type)));
        }
        if (!index) {
            return comp_.report(
                u_, src, sema::error::COMPTIME_EVALUATION_FAILED, "index is undefined");
        }

        // What an undefined sequence or pointer leads to is undefined too
        const auto led_to{elem_type ? elem_type : pointee};
        ASSERT(value.data.is<ip::undefined_value>() && led_to,
               "a known array, slice or pointer holds its elements or an address");
        return pool.intern(ip::undefined_value{}, *led_to);
    }

    const auto small{index->to_i128()};
    const auto count{agg ? agg->elements.size() : text->size()};

    // A sentinel-terminated array's sentinel sits just past its elements
    const auto arr{value.type ? value.type->get_data().as_opt<types::array>() : stdx::none};
    if (small && *small == static_cast<i128>(count) && arr && arr->null_terminated) {
        return intern_int(pool, big_int{i128{0}}, *elem_type);
    }

    if (!small || *small < 0 || *small >= static_cast<i128>(count)) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            std::string{gir::checks::INDEX_OUT_OF_BOUNDS});
    }

    // A string's elements are its bytes
    const auto at_index{static_cast<usize>(*small)};
    if (text) {
        return intern_int(
            pool, big_int{static_cast<u128>(static_cast<u8>((*text)[at_index]))}, *elem_type);
    }
    const auto element{agg->elements[at_index]};
    return element.value_or(pool.intern(ip::undefined_value{}, *elem_type));
}

} // namespace ghoti::sema::analysis
