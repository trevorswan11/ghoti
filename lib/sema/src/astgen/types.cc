#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "module/sema/error.hh"
#include "sema/astgen/internal.hh"
#include "sema/uir/uir.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema::astgen {

namespace {

// A function literal marked `@[testing]`, directly or through the declaration it initializes
[[nodiscard]] auto is_testing_fn(const ast::function_expr&           fn,
                                 stdx::option<const ast::decl_stmt&> decl) -> bool {
    if (fn.attributes && fn.attributes->find(ast::attribute_kind::TESTING)) { return true; }
    return decl && decl->attributes && decl->attributes->find(ast::attribute_kind::TESTING);
}

// A function C may call keeps C's convention unless it names one, and any other is ghoti's own
[[nodiscard]] auto conv_of(const ast::function_expr& fn, stdx::option<const ast::decl_stmt&> decl)
    -> ast::calling_convention {
    if (fn.has_explicit_conv) { return fn.conv; }
    const auto has_attr{[&](ast::attribute_kind kind) {
        return (fn.attributes && fn.attributes->find(kind)) ||
               (decl && decl->attributes && decl->attributes->find(kind));
    }};
    const bool for_c{fn.is_extern || fn.variadic || has_attr(ast::attribute_kind::NAKED) ||
                     (decl && (decl->has_modifier(ast::decl_modifiers::EXPORT) ||
                               decl->has_modifier(ast::decl_modifiers::EXTERN)))};
    return for_c ? ast::calling_convention::C : ast::calling_convention::AUTO;
}

// A thin `extern fn(...)` points at C code unless it names a convention
[[nodiscard]] auto conv_of(const ast::explicit_function_type& fn) -> ast::calling_convention {
    if (fn.has_explicit_conv) { return fn.conv; }
    return fn.is_extern ? ast::calling_convention::C : ast::calling_convention::AUTO;
}

[[nodiscard]] auto pointer_flags(ast::type_modifier modifier) -> u32 {
    u32 out{0};
    if (modifier.is_mutable_ref() || modifier.is_mutable_ptr()) { out |= flags::MUT; }
    if (modifier.is_poly()) { out |= flags::POLY | flags::MUT; }
    if (modifier.is_volatile()) { out |= flags::VOLATILE | flags::MUT; }
    return out;
}

} // namespace

auto generator::type(ast::explicit_type_id id) -> ref {
    const auto modifier{id.get_modifier()};
    // `^align(n) T` carries its alignment after its flags
    if (id.get_kind() == ast::explicit_type_kind::ALIGNED) {
        const auto& aligned{ast_.get_as<ast::explicit_aligned_type>(id)};
        const auto  pointee{type(aligned.pointee)};
        const auto  alignment{expr(aligned.alignment)};
        return add_pl(
            tag::ptr_type_aligned,
            writer().ref_field(pointee).u32_field(pointer_flags(modifier)).ref_field(alignment),
            id);
    }
    const auto inner{type_inner(id)};
    if (modifier.is_value()) { return inner; }
    const auto t{modifier.is_ref() ? tag::ref_type : tag::ptr_type};
    const auto made{add_pl(t, writer().ref_field(inner).u32_field(pointer_flags(modifier)), id)};
    if (const auto region{ast_.borrow_region_of(id)}) { name_region(made, *region); }
    return made;
}

auto generator::optional_type(stdx::option<ast::explicit_type_id> id) -> stdx::option<ref> {
    if (!id) { return stdx::none; }
    return type(*id);
}

auto generator::type_inner(ast::explicit_type_id id) -> ref {
    return with_regions(unregioned_type(id), id);
}

auto generator::unregioned_type(ast::explicit_type_id id) -> ref {
    using ast::explicit_type_kind;
    switch (id.get_kind()) {
    case explicit_type_kind::IDENT: {
        // A raw `@"i64"` names the declaration it spells, as it does where a value is written
        const auto& ident{ast_.get_as<ast::identifier_expr>(id)};
        if (id.get_token_type() == syntax::token_type_t::IDENT &&
            lookup(ident.name).is<lookup_hit>()) {
            return identifier(id, ast_.location_of(id), ident.name, use::VALUE).value;
        }

        if (const auto prim{primitive_named(ident.name, id.get_token_type(), id)}) { return *prim; }
        if (const auto builtin{id.get_builtin()}) {
            return add_un(tag::builtin_ref, {}, static_cast<u32>(*builtin), id);
        }
        return identifier(id, ast_.location_of(id), ident.name, use::VALUE).value;
    }
    case explicit_type_kind::DOT: {
        const auto& dot{ast_.get_as<ast::dot_expr>(id)};
        return add_pl(tag::field_val,
                      writer()
                          .ref_field(expr(dot.object))
                          .str_field(name_of(dot.member))
                          .u32_field(dot.is_proven ? flags::PROVEN : 0U),
                      id);
    }
    case explicit_type_kind::CALL:
        return call(id, ast_.location_of(id), ast_.get_as<ast::call_expr>(id));
    case explicit_type_kind::FUNCTION:
        return fn_type(id, ast_.get_as<ast::explicit_function_type>(id));
    case explicit_type_kind::RECURSIVE: return type(ast_.get_as<ast::explicit_type_id>(id));
    case explicit_type_kind::STRUCT:    return struct_decl(id, ast_.get_as<ast::struct_expr>(id));
    case explicit_type_kind::ENUM:      return enum_decl(id, ast_.get_as<ast::enum_expr>(id));
    case explicit_type_kind::UNION:     return union_decl(id, ast_.get_as<ast::union_expr>(id));
    case explicit_type_kind::INTERFACE:
        return interface_decl(id, ast_.get_as<ast::interface_expr>(id));
    case explicit_type_kind::ARRAY: {
        const auto& array{ast_.get_as<ast::explicit_array_type>(id)};
        u32         bits{0};
        if (array.mut_elements) { bits |= flags::MUT; }
        if (array.null_terminated) { bits |= flags::SENTINEL; }
        if (array.poly_elements) { bits |= flags::POLY; }
        const auto len{optional_expr(array.dimension)};
        const auto elem{type(array.inner_explicit_type)};
        if (!array.dimension) {
            auto record{writer()};
            record.ref_field(elem).u32_field(bits);
            if (array.alignment) { record.ref_field(expr(*array.alignment)); }
            const auto made{
                add_pl(array.alignment ? tag::slice_type_aligned : tag::slice_type, record, id)};
            if (const auto region{ast_.slice_region_of(id)}) { name_region(made, *region); }
            return made;
        }
        return add_pl(tag::array_type, writer().ref_field(len).ref_field(elem).u32_field(bits), id);
    }
    case explicit_type_kind::DYN: {
        const auto& dyn{ast_.get_as<ast::explicit_dyn_type>(id)};
        const auto  iface{type(dyn.interface_type)};
        if (dyn.negated) { return add_un(tag::negated_type, iface, 0, id); }

        std::vector<std::pair<std::string_view, ref>> bindings;
        bindings.reserve(dyn.assoc_bindings.size());
        for (const auto& binding : dyn.assoc_bindings) {
            bindings.emplace_back(name_of(binding.name), type(binding.type));
        }
        auto record{writer()};
        record.ref_field(iface).count(bindings.size());
        for (const auto& [name, bound] : bindings) { record.str_field(name).ref_field(bound); }
        return add_pl(dyn.bare ? tag::bound_type : tag::dyn_type, record, id);
    }
    case explicit_type_kind::EXPR:    return expr(ast_.get_as<ast::explicit_expr_type>(id).expr);
    // `type` lowers a `^align(n) T` with its alignment, which a pointee's id never is
    case explicit_type_kind::ALIGNED: return type(id);
    }
    UNREACHABLE("every explicit type kind has a lowering");
}

auto generator::field_type_body(ast::explicit_type_id id) -> std::vector<inst_id> {
    const bool outer{std::exchange(in_field_type_, true)};
    auto       body{type_body(id)};
    in_field_type_ = outer;
    return body;
}

auto generator::type_body(ast::explicit_type_id id) -> std::vector<inst_id> {
    std::vector<inst_id> body;
    const body_guard     guard{*this, body};
    yields(type(id), id);
    return body;
}

auto generator::fn_type(ast::explicit_type_id id, const ast::explicit_function_type& fn) -> ref {
    const auto       regions{declare_regions(fn.region_params)};
    std::vector<ref> params;
    params.reserve(fn.parameter_types.size());
    for (const auto param : fn.parameter_types) { params.emplace_back(type(param)); }
    const auto ret{type(fn.explicit_return_type)};
    u32        bits{0};
    if (fn.variadic) { bits |= flags::VARIADIC; }
    if (fn.is_extern) { bits |= flags::EXTERN_FN; }
    if (fn.is_dyn_fn) { bits |= flags::DYN_FN; }
    if (fn.is_impl_fn) { bits |= flags::IMPL_FN; }
    if (fn.has_explicit_conv) { bits |= flags::EXPLICIT_CONV; }

    auto record{writer()};
    record.refs_field(params).count(fn.parameter_names.size());
    for (const auto name : fn.parameter_names) { record.str_field(name_of(name)); }
    record.ref_field(ret).u32_field(static_cast<u32>(conv_of(fn))).u32_field(bits);
    const auto made{add_pl(tag::fn_type, record, id)};
    if (regions.scope) { out_.set_declared_regions(*as_inst(made), *regions.scope); }
    return made;
}

auto generator::begin_aggregate(source src) -> inst_id {
    auto& added{push_scope(scope_kind::NAMESPACE)};
    added.is_boundary  = true;
    added.is_aggregate = true;
    added.type_name    = std::exchange(pending_type_name_, {});
    added.own_type     = std::exchange(pending_own_type_, stdx::none);
    const auto inst{reserve(std::move(src))};
    if (added.own_type) { added.own_type->value = inst_ref(inst); }
    return inst;
}

auto generator::write_captures(record_writer&                   record,
                               const std::vector<capture_slot>& captures,
                               const std::vector<ref>&          outer) -> void {
    record.count(captures.size());
    for (usize i{0}; i < captures.size(); ++i) {
        const auto& slot{captures[i]};
        u32         bits{slot.reads_value ? 0U : u32{flags::CAPTURE_UNREAD}};
        if (slot.by_ref) {
            bits |= flags::CAPTURE_BY_REF;
            if (slot.receiver_only) { bits |= flags::CAPTURE_RECEIVER; }
        } else if (slot.shared) {
            bits |= flags::CAPTURE_SHARED;
        } else if (slot.owned) {
            bits |= flags::CAPTURE_OWNED;
        }
        if (slot.explicit_copy) { bits |= flags::CAPTURE_EXPLICIT; }
        record.ref_field(outer[i]).u32_field(bits).str_field(slot.name);
    }
}

auto generator::finish_aggregate(source src)
    -> std::pair<std::vector<capture_slot>, std::vector<ref>> {
    const auto captures{scopes_.back()->captures};
    const auto copy{std::move(*scopes_.back())};
    pop_scope();
    return {captures, outer_captures(copy, std::move(src))};
}

auto generator::struct_decl(const source& src, const ast::struct_expr& node) -> ref {
    // Taken first, so a struct its fields name isn't pinned too
    const bool pinned{std::exchange(pending_pinned_, false)};
    const auto marks{std::exchange(pending_marks_, {})};
    const auto deriving{std::exchange(pending_derives_, {})};
    const bool declared{std::exchange(pending_declared_, false)};
    if (node.is_tuple()) {
        std::vector<ref> elements;
        elements.reserve(node.elements.size());
        for (const auto element : node.elements) { elements.emplace_back(type(element)); }
        u32 bits{0};
        if (node.is_extern) { bits |= flags::AGG_EXTERN; }
        if (node.spreads_pack) { bits |= flags::TUPLE_SPREAD; }
        return add_pl(tag::tuple_type, writer().refs_field(elements).u32_field(bits), src);
    }
    // Like a union's tag, the backing integer lowers in the enclosing scope before the members
    const auto inst{begin_aggregate(src)};
    const auto regions{declare_regions(node.region_params)};
    if (regions.scope) { out_.set_declared_regions(inst, *regions.scope); }
    std::vector<inst_id> backing;
    if (node.backing_type) { backing = type_body(*node.backing_type); }
    const auto released_when{release_condition(marks)};
    const auto derives{lower_aggregate_derives(deriving)};
    const auto fields{spliced_group(node.fields, node.cfg_groups, inst)};
    const auto members{spliced_group(node.members, node.member_cfg_groups)};
    for (const auto& field : fields) {
        DISCARD(declare_member(
            name_of(field.name), location_of(field.name), {.kind = binding_kind::FIELD}));
    }

    struct field_record {
        std::string_view     name{};
        u32                  bits{0};
        std::vector<inst_id> type{};
        std::vector<inst_id> default_value{};
        std::vector<inst_id> attrs{};
    };
    std::vector<field_record> lowered_fields;
    const auto                decls{namespace_members(inst, members, node.tests)};
    for (const auto& field : fields) {
        field_record record{
            .name = name_of(field.name),
            .bits = access_bits(field.access()) | (field.is_mutable ? flags::FIELD_MUT : 0U),
        };
        check_access(field.access(), ast::node_id{field.name});
        functions_.emplace_back();
        record.type = field_type_body(field.explicit_type);
        if (field.default_value) { record.default_value = value_body(*field.default_value); }
        lower_attributes(field.attributes, stdx::none, record.attrs);
        functions_.pop_back();
        lowered_fields.emplace_back(std::move(record));
    }
    const bool points{std::ranges::any_of(
        lowered_fields, [&](const field_record& field) { return may_hold_pointer(field.type); })};
    // An allocator's stands for what memory it gives
    if (!points && !marks.allocator) { report_unused_regions(regions.scope); }
    const auto [captures, outer]{finish_aggregate(src)};

    u32 bits{0};
    if (node.is_extern) { bits |= flags::AGG_EXTERN; }
    if (node.is_packed) { bits |= flags::AGG_PACKED; }
    if (node.is_opaque) { bits |= flags::AGG_OPAQUE; }
    if (pinned) { bits |= flags::AGG_PINNED; }
    if (marks.move_only) { bits |= flags::AGG_MOVE_ONLY; }
    if (marks.must_release) { bits |= flags::AGG_MUST_RELEASE; }
    if (marks.allocator) { bits |= flags::AGG_ALLOCATOR; }
    if (declared) { bits |= flags::AGG_DECLARED; }
    auto record{writer()};
    record.u32_field(bits).body_field(backing);
    write_captures(record, captures, outer);
    record.count(lowered_fields.size());
    for (const auto& field : lowered_fields) {
        record.str_field(field.name)
            .u32_field(field.bits)
            .body_field(field.type)
            .body_field(field.default_value)
            .body_field(field.attrs);
    }
    record.count(decls.size());
    for (const auto d : decls) { record.decl_field(d); }
    write_derives(record, derives);
    record.body_field(released_when);
    fill_pl(inst, tag::struct_decl, record);
    return inst_ref(inst);
}

auto generator::union_decl(const source& src, const ast::union_expr& node) -> ref {
    const auto marks{std::exchange(pending_marks_, {})};
    const auto deriving{std::exchange(pending_derives_, {})};
    // Tag type lowers in enclosing scope before union members, so referenced locals capture
    const auto inst{begin_aggregate(src)};
    const auto regions{declare_regions(node.region_params)};
    if (regions.scope) { out_.set_declared_regions(inst, *regions.scope); }
    std::vector<inst_id> tag_type;
    std::vector<inst_id> backing;
    if (node.tag_type) { tag_type = type_body(*node.tag_type); }
    if (node.backing_type) { backing = type_body(*node.backing_type); }
    const auto released_when{release_condition(marks)};
    const auto derives{lower_aggregate_derives(deriving)};
    const auto fields{spliced_group(node.fields, node.cfg_groups, inst)};
    const auto members{spliced_group(node.members, node.member_cfg_groups)};
    for (const auto& field : fields) {
        DISCARD(declare_member(
            name_of(field.name), location_of(field.name), {.kind = binding_kind::FIELD}));
    }

    struct field_record {
        std::string_view     name{};
        std::vector<inst_id> type{};
        std::vector<inst_id> attrs{};
    };
    std::vector<field_record> lowered_fields;
    const auto                decls{namespace_members(inst, members, node.tests)};
    for (const auto& field : fields) {
        field_record record{.name = name_of(field.name)};
        functions_.emplace_back();
        record.type = field_type_body(field.explicit_type);
        lower_attributes(field.attributes, stdx::none, record.attrs);
        functions_.pop_back();
        lowered_fields.emplace_back(std::move(record));
    }
    const bool points{std::ranges::any_of(
        lowered_fields, [&](const field_record& field) { return may_hold_pointer(field.type); })};
    // An allocator's stands for what memory it gives
    if (!points && !marks.allocator) { report_unused_regions(regions.scope); }
    const auto [captures, outer]{finish_aggregate(src)};

    u32 bits{0};
    if (node.is_extern) { bits |= flags::AGG_EXTERN; }
    if (node.is_packed) { bits |= flags::AGG_PACKED; }
    if (marks.move_only) { bits |= flags::AGG_MOVE_ONLY; }
    if (marks.must_release) { bits |= flags::AGG_MUST_RELEASE; }
    auto record{writer()};
    record.u32_field(bits)
        .u32_field(static_cast<u32>(node.tag))
        .body_field(tag_type)
        .body_field(backing);
    write_captures(record, captures, outer);
    record.count(lowered_fields.size());
    for (const auto& field : lowered_fields) {
        record.str_field(field.name).body_field(field.type).body_field(field.attrs);
    }
    record.count(decls.size());
    for (const auto d : decls) { record.decl_field(d); }
    write_derives(record, derives);
    record.body_field(released_when);
    fill_pl(inst, tag::union_decl, record);
    return inst_ref(inst);
}

auto generator::enum_decl(const source& src, const ast::enum_expr& node) -> ref {
    const auto marks{std::exchange(pending_marks_, {})};
    const auto deriving{std::exchange(pending_derives_, {})};
    // Like a union's tag, the backing type is lowered before the enum's own members exist
    const auto           inst{begin_aggregate(src)};
    std::vector<inst_id> underlying;
    if (node.underlying) { underlying = type_body(*node.underlying); }
    const auto released_when{release_condition(marks)};
    const auto derives{lower_aggregate_derives(deriving)};
    const auto values{spliced_group(node.enumerations, node.cfg_groups, inst)};
    const auto members{spliced_group(node.members, node.member_cfg_groups)};
    for (const auto& value : values) {
        DISCARD(declare_member(
            name_of(value.name), location_of(value.name), {.kind = binding_kind::FIELD}));
    }

    std::vector<std::pair<std::string_view, std::vector<inst_id>>> lowered_values;
    const auto decls{namespace_members(inst, members, node.tests)};
    for (const auto& value : values) {
        functions_.emplace_back();
        lowered_values.emplace_back(
            name_of(value.name), value.value ? value_body(*value.value) : std::vector<inst_id>{});
        functions_.pop_back();
    }
    const auto [captures, outer]{finish_aggregate(src)};

    auto record{writer()};
    record
        .u32_field((node.non_exhaustive ? flags::NON_EXHAUSTIVE : 0U) |
                   (marks.move_only ? flags::ENUM_MOVE_ONLY : 0U) |
                   (marks.must_release ? flags::ENUM_MUST_RELEASE : 0U))
        .body_field(underlying);
    write_captures(record, captures, outer);
    record.count(lowered_values.size());
    for (const auto& [name, body] : lowered_values) { record.str_field(name).body_field(body); }
    record.count(decls.size());
    for (const auto d : decls) { record.decl_field(d); }
    write_derives(record, derives);
    record.body_field(released_when);
    fill_pl(inst, tag::enum_decl, record);
    return inst_ref(inst);
}

auto generator::configured_members(const ast::interface_expr& written) -> ast::interface_expr {
    ankerl::unordered_dense::set<usize> dropped;
    for (const auto& group : written.cfg_groups) {
        const auto taken{cfg_.select_arm_of(group.arms)};
        for (const auto& arm : group.arms) {
            if (taken && &arm == taken.get()) { continue; }
            for (const auto name : arm.items) { dropped.insert(ast::node_id{name}.get_index()); }
        }
    }

    bool       kept{true};
    const auto leaves_out{[&](const auto& member) {
        // The wrapper that fills in a method's defaults follows it, and goes where it goes
        if (ast::wrapped_name(name_of(member.name))) { return !kept; }
        const auto gate{ast::attribute_arg(member.attributes, ast::attribute_kind::CFG)};
        kept = !dropped.contains(ast::node_id{member.name}.get_index()) &&
               (!gate || cfg_.eval_predicate(*gate).value_or(false));
        return !kept;
    }};
    auto       node{written};
    std::erase_if(node.assoc_types, leaves_out);
    std::erase_if(node.assoc_consts, leaves_out);
    std::erase_if(node.methods, leaves_out);
    return node;
}

auto generator::interface_decl(const source& src, const ast::interface_expr& written) -> ref {
    const auto node{configured_members(written)};
    const auto inst{begin_aggregate(src)};
    functions_.emplace_back();
    const auto pop_state{gsl::finally([this] { functions_.pop_back(); })};

    // Associated types and constants are names method signatures and default bodies can read
    std::vector<inst_id> header;
    {
        const body_guard guard{*this, header};
        u32              slot{0};
        const auto       bind_assoc{[&](ast::identifier_handle name) {
            const auto bound{add_pl(
                tag::bind, writer().str_field(name_of(name)).u32_field(slot++).u32_field(0), name)};
            DISCARD(declare_member(
                name_of(name), location_of(name), {.kind = binding_kind::VALUE, .value = bound}));
        }};
        for (const auto& assoc : node.assoc_types) { bind_assoc(assoc.name); }
        for (const auto& assoc : node.assoc_consts) { bind_assoc(assoc.name); }
    }

    struct assoc_record {
        std::string_view     name{};
        std::vector<inst_id> type{};
        std::vector<inst_id> default_value{};
    };
    std::vector<assoc_record> types;
    for (const auto& assoc : node.assoc_types) {
        note_declared(ast::node_id{assoc.name});
        types.emplace_back<assoc_record>({
            name_of(assoc.name),
            type_body(assoc.annotation),
            assoc.default_type ? type_body(*assoc.default_type) : std::vector<inst_id>{},
        });
    }
    std::vector<assoc_record> consts;
    for (const auto& assoc : node.assoc_consts) {
        note_declared(ast::node_id{assoc.name});
        consts.emplace_back<assoc_record>({
            name_of(assoc.name),
            type_body(assoc.explicit_type),
            assoc.default_value ? value_body(*assoc.default_value) : std::vector<inst_id>{},
        });
    }

    struct method_record {
        std::string_view     name{};
        u32                  bits{0};
        std::vector<inst_id> signature{};
        std::vector<inst_id> attrs{};
    };
    std::vector<method_record> methods;
    // A method shares the names its associated items and the other methods take
    std::vector<std::pair<std::string_view, source_location>> named;
    named.reserve(node.assoc_types.size());
    for (const auto& assoc : node.assoc_types) {
        named.emplace_back(name_of(assoc.name), location_of(assoc.name));
    }
    for (const auto& assoc : node.assoc_consts) {
        named.emplace_back(name_of(assoc.name), location_of(assoc.name));
    }
    for (const auto& method : node.methods) {
        const auto name{name_of(method.name)};
        if (const auto taken{std::ranges::find(named, name, &decltype(named)::value_type::first)};
            taken != named.end()) {
            report_redeclared(location_of(method.name),
                              sema::error::IDENTIFIER_REDECLARATION,
                              fmt::format("Redeclaration of symbol '{}'", name),
                              name,
                              taken->second);
            continue;
        }
        named.emplace_back(name, location_of(method.name));
        note_declared(ast::node_id{method.name});
        check_access(method.access(), ast::node_id{method.name});

        method_record record{
            .name = name_of(method.name),
            .bits = access_bits(method.access()),
        };
        {
            const body_guard guard{*this, record.signature};
            yields(lower_function(method.signature,
                                  ast_.get_as<ast::function_expr>(method.signature),
                                  stdx::none,
                                  method.attributes),
                   method.signature);
        }
        const auto& signature{ast_.get_as<ast::function_expr>(method.signature)};
        check_releases(method.attributes,
                       signature.self.transform([](const auto& self) { return self.modifier; }),
                       false);
        lower_attributes(method.attributes, stdx::none, record.attrs, true);
        methods.emplace_back(std::move(record));
    }

    std::vector<std::vector<inst_id>> requirements;
    requirements.reserve(node.requirements.size());
    for (const auto requirement : node.requirements) {
        requirements.emplace_back(type_body(requirement));
    }
    const auto [captures, outer]{finish_aggregate(src)};

    auto record{writer()};
    write_captures(record, captures, outer);
    record.body_field(header);
    for (const auto* list : {&types, &consts}) {
        record.count(list->size());
        for (const auto& assoc : *list) {
            record.str_field(assoc.name).body_field(assoc.type).body_field(assoc.default_value);
        }
    }
    record.count(methods.size());
    for (const auto& method : methods) {
        record.str_field(method.name)
            .u32_field(method.bits)
            .body_field(method.signature)
            .body_field(method.attrs);
    }
    record.count(requirements.size());
    for (const auto& requirement : requirements) { record.body_field(requirement); }
    fill_pl(inst, tag::interface_decl, record);
    return inst_ref(inst);
}

auto generator::namespace_members(inst_id                           inst,
                                  const ast::member_list&           members,
                                  gsl::span<const ast::stmt_handle> tests) -> std::vector<decl_id> {
    std::vector<decl_id>                                   decls;
    std::vector<std::pair<decl_id, const ast::decl_stmt*>> bodies;
    for (const auto member : members) {
        const ast::node_id id{member};
        if (const auto decl{ast_.get_as_opt<ast::decl_stmt>(id)}) {
            check_decl_modifiers(id, *decl, false);
            const auto index{add_value_decl(*decl, id, inst)};
            decls.emplace_back(index);
            bodies.emplace_back(index, decl.get());
            const auto fn{decl->value ? ast_.get_as_opt<ast::function_expr>(*decl->value)
                                      : stdx::none};
            DISCARD(declare_member(name_of(decl->name),
                                   location_of(decl->name),
                                   {
                                       .kind         = binding_kind::DECL,
                                       .decl         = index,
                                       .mutable_decl = decl->has_modifier(ast::decl_modifiers::MUT),
                                       .takes_self   = fn && fn->self,
                                   }));
            continue;
        }
        const auto& import{ast_.get_as<ast::import_stmt>(id)};
        const auto  index{add_import_decl(id, import, inst)};
        decls.emplace_back(index);
        if (const auto named{import.get_binding(ast_)}) {
            note_declared(ast::node_id{named->first});
            DISCARD(declare_member(named->second,
                                   import_location(id, import),
                                   {.kind = binding_kind::DECL, .decl = index}));
        }
    }
    for (const auto& [index, decl] : bodies) { lower_decl_bodies(index, *decl); }

    // A test in an aggregate runs like one at the top level, and sees the aggregate's names
    const bool in_body{std::ranges::any_of(
        functions_, [](const function_state& f) { return f.allows_return || f.testing; })};
    for (const auto test : tests) {
        const ast::node_id id{test};
        if (in_body) {
            report(location_of(id),
                   sema::error::ILLEGAL_TEST_LOCATION,
                   "A `test` can't be declared in an aggregate inside a function or test, like "
                   "a type constructor's; move it to a type declared at the top level");
            continue;
        }
        if (!cx_.cfg.testing) { continue; }
        const auto index{out_.add_decl({.kind = decl_kind::TEST, .node = id, .owner = inst})};
        out_.root_namespace_mut().decls.emplace_back(index);
        lower_test(index, ast_.get_as<ast::test_stmt>(id));
    }
    out_.add_namespace({.owner = inst, .decls = decls});
    return decls;
}

auto generator::lower_param(const ast::function_expr::parameter& param,
                            u32                                  extra_flags,
                            bool                                 bodyless) -> ref {
    // The type comes first, so a parameter can't name itself in it
    const auto type_insts{param.explicit_type ? type_body(*param.explicit_type)
                                              : std::vector<inst_id>{}};
    const auto default_insts{param.default_value ? value_body(*param.default_value)
                                                 : std::vector<inst_id>{}};
    const auto name{ast_.get_as_opt<ast::identifier_expr>(param.name)};
    const bool drops{!param.is_comptime && !param.is_comptime_written &&
                     (!param.explicit_type || !never_drops(*param.explicit_type))};

    u32 bits{extra_flags};
    if (param.is_comptime || param.is_comptime_written) { bits |= flags::PARAM_COMPTIME; }
    if (param.is_comptime_written) { bits |= flags::PARAM_COMPTIME_WRITTEN; }
    if (param.is_pack) { bits |= flags::PARAM_PACK; }
    if (param.is_written) { bits |= flags::PARAM_WRITTEN; }
    if (!name) { bits |= flags::PARAM_DISCARDED; }
    // What `@TypeOf(x)` is shows only once it is evaluated
    const auto call{param.explicit_type &&
                            param.explicit_type->get_kind() == ast::explicit_type_kind::CALL
                        ? ast_.get_as_opt<ast::call_expr>(*param.explicit_type)
                        : stdx::none};
    const bool builtin_type{call && ast::node_id{call->function}.get_builtin()};
    // A primitive, or a borrow of one, holds nothing
    const bool primitive{[&] {
        if (type_insts.empty() || out_.tag_of(type_insts.back()) != tag::yield) { return false; }
        const auto yielded{as_inst(out_.data_of(type_insts.back()).un.operand)};
        if (!yielded || out_.tag_of(*yielded) != tag::ref_type) { return !yielded; }
        return !as_inst(*record_reader{out_, out_.data_of(*yielded).pl.extra}.ref_field());
    }()};
    const bool named{param.explicit_type &&
                     (param.explicit_type->get_kind() == ast::explicit_type_kind::IDENT ||
                      param.explicit_type->get_kind() == ast::explicit_type_kind::CALL ||
                      param.explicit_type->get_kind() == ast::explicit_type_kind::DOT) &&
                     !primitive};
    const bool inferred{
        type_insts.empty() ||
        (out_.tag_of(type_insts.back()) == tag::yield &&
         as_well_known(out_.data_of(type_insts.back()).un.operand) == well_known::auto_type)};
    // What an alias, `auto` or `@TypeOf(x)` is, and each value of a pack, shows only once evaluated
    const bool computed{builtin_type || named || inferred || param.is_pack};
    const auto view{param.explicit_type &&
                            param.explicit_type->get_kind() == ast::explicit_type_kind::ARRAY
                        ? ast_.get_as_opt<ast::explicit_array_type>(*param.explicit_type)
                        : stdx::none};
    const bool is_slice{view && !view->dimension};
    if (!computed) {
        check_releases(param.attributes,
                       param.explicit_type.transform([](auto type) { return type.get_modifier(); }),
                       true,
                       is_slice);
    }
    const auto releases{param.attributes ? param.attributes->find(ast::attribute_kind::RELEASES)
                                         : stdx::none};
    if (releases) { check_on_success(*releases, is_slice || computed); }
    if (releases && releases->args.empty()) { bits |= flags::PARAM_RELEASES; }
    bits |= ending_flags(param.attributes);

    const auto added{add_pl(tag::param,
                            writer()
                                .str_field(name ? name->name : std::string_view{})
                                .body_field(type_insts)
                                .body_field(default_insts)
                                .u32_field(bits)
                                .u32_field(0),
                            param.name)};
    if (name) {
        note_declared(param.name);
        DISCARD(declare(name->name,
                        location_of(param.name),
                        {.kind      = binding_kind::VALUE,
                         .value     = added,
                         .name_node = ast::node_id{param.name},
                         .drops     = drops},
                        bodyless));
    } else if (drops && !bodyless) {
        // Nothing can name it, but the body still owns what it was handed
        push_drop(added);
    }
    return added;
}

auto generator::lower_capture_clause(const ast::function_expr& fn)
    -> std::vector<stdx::option<ref>> {
    std::vector<stdx::option<ref>> inits(fn.captures.size());
    if (fn.captures.empty()) { return inits; }
    const bool enclosed{std::ranges::any_of(scopes_, [](const auto& s) {
        return s->kind == scope_kind::FUNCTION || s->kind == scope_kind::TEST;
    })};
    if (!enclosed) {
        report(location_of(fn.captures.front().name),
               sema::error::ILLEGAL_CLOSURE_CAPTURE,
               "A capture clause takes values from an enclosing function, which a module-level "
               "function doesn't have");
        return inits;
    }

    ankerl::unordered_dense::set<std::string_view> seen;
    for (usize i{0}; i < fn.captures.size(); ++i) {
        const auto& entry{fn.captures[i]};
        const auto  name{name_of(entry.name)};
        const auto  at{location_of(entry.name)};
        if (!seen.insert(name).second) {
            report(at,
                   sema::error::ILLEGAL_CLOSURE_CAPTURE,
                   "'{}' is listed twice in this capture clause",
                   name);
            continue;
        }

        // `n = e` is computed here, where the closure is made
        if (entry.init) {
            inits[i] = expr(*entry.init);
            continue;
        }

        const auto found{lookup(name)};
        const auto hit{found.as_opt<lookup_hit>()};
        if (hit) { note_name(ast::node_id{entry.name}, hit->found); }
        if (!hit || hit->found.kind == binding_kind::LABEL ||
            hit->found.kind == binding_kind::FIELD) {
            report(at,
                   sema::error::ILLEGAL_CLOSURE_CAPTURE,
                   "'{}' isn't a local of an enclosing function, so it can't be captured",
                   name);
            continue;
        }
        const auto inst{as_inst(hit->found.value)};
        const auto comptime_param{[&] {
            if (!inst || out_.tag_of(*inst) != tag::param) { return false; }
            record_reader param{out_, out_.data_of(*inst).pl.extra};
            param.skip_str().skip_body().skip_body();
            return (param.u32_field() & flags::PARAM_COMPTIME) != 0;
        }};
        // A `const` generic that captures holds a runtime environment, which a closure can copy
        const auto holds_env{[&] {
            record_reader local{out_, out_.data_of(*inst).pl.extra};
            return std::ranges::any_of(local.skip_str().skip_ref().body_field(),
                                       [&](inst_id i) { return out_.tag_of(i) == tag::closure; });
        }};
        const bool const_local{inst && out_.tag_of(*inst) == tag::const_local};
        const bool known{hit->found.kind == binding_kind::DECL || (const_local && !holds_env()) ||
                         comptime_param()};
        if (known) {
            report(at,
                   sema::error::ILLEGAL_CLOSURE_CAPTURE,
                   "'{}' is known at compile time and isn't captured; remove it from the capture "
                   "clause",
                   name);
        }
    }
    return inits;
}

auto generator::where_bodies(const std::vector<ast::where_item>& items)
    -> std::vector<std::pair<std::vector<inst_id>, std::vector<inst_id>>> {
    std::vector<std::pair<std::vector<inst_id>, std::vector<inst_id>>> bodies;
    for (const auto& item : items) {
        if (item.condition) {
            bodies.emplace_back(std::vector<inst_id>{}, value_body(*item.condition));
            continue;
        }
        for (const auto iface : item.interfaces) {
            bodies.emplace_back(type_body(*item.subject), type_body(iface));
        }
    }
    return bodies;
}

auto generator::write_where(
    record_writer&                                                            record,
    const std::vector<std::pair<std::vector<inst_id>, std::vector<inst_id>>>& bodies) -> void {
    record.count(bodies.size());
    for (const auto& [subject, bound] : bodies) { record.body_field(subject).body_field(bound); }
}

auto generator::lower_function(ast::node_id                             id,
                               const ast::function_expr&                fn,
                               stdx::option<const ast::decl_stmt&>      decl,
                               const stdx::option<ast::attribute_list>& member) -> ref {
    // An `async gen fn` both yields and awaits
    const bool generator{fn.kind == ast::function_kind::GEN ||
                         fn.kind == ast::function_kind::ASYNC_GEN};
    const bool async_fn{fn.kind == ast::function_kind::ASYNC ||
                        fn.kind == ast::function_kind::ASYNC_GEN};
    const auto self{fn.self.transform([](const auto& given) { return given.modifier; })};
    check_releases(fn.attributes, self, false);
    if (decl) { check_releases(decl->attributes, self, false); }
    // Only this function's own `return`s are marked, not those of the functions inside it
    const auto outer_marks{std::exchange(returned_marks_, std::exchange(pending_fn_marks_, {}))};
    const bool outer_marked{std::exchange(marked_result_, false)};
    auto outer_derives{std::exchange(returned_derives_, std::exchange(pending_fn_derives_, {}))};
    const auto restore_marks{gsl::finally([&] {
        if (returned_marks_.at && !marked_result_) {
            report(*returned_marks_.at,
                   sema::error::ILLEGAL_ATTRIBUTE,
                   "This marks the type a function returns, and none of this one's `return`s "
                   "writes a struct, union or enum; put it on the declaration of the type");
        }
        returned_marks_   = outer_marks;
        marked_result_    = outer_marked;
        returned_derives_ = std::move(outer_derives);
    })};
    const auto inits{lower_capture_clause(fn)};
    const bool outer_field{std::exchange(in_field_type_, false)};
    const auto regions{declare_regions(fn.region_params)};
    auto&      boundary{push_scope(scope_kind::FUNCTION)};
    boundary.mutated   = mutated_within(id);
    boundary.receivers = receivers_within(id);
    for (const auto& entry : fn.captures) {
        if (!entry.init) {
            boundary.listed.try_emplace(name_of(entry.name),
                                        listed_capture{entry.how, location_of(entry.name)});
        }
    }
    functions_.emplace_back<function_state>({.allows_return = true,
                                             .allows_defer  = true,
                                             .testing       = is_testing_fn(fn, decl),
                                             .generator     = generator,
                                             .async_fn      = async_fn});
    // A signature without a body binds its parameter names for dependent types alone
    const bool bodyless{!fn.body};

    std::vector<inst_id>                          params;
    std::vector<std::pair<u32, std::vector<ref>>> impl_bounds;
    std::vector<type_bound>                       param_regions;
    {
        const body_guard guard{*this, params};
        if (fn.self) {
            const auto name{name_of(fn.self->name)};
            const auto ends{ending_flags(fn.attributes) |
                            (decl ? ending_flags(decl->attributes) : 0U) | ending_flags(member)};
            const auto added{add_pl(tag::param,
                                    writer()
                                        .str_field(name)
                                        .body_field({})
                                        .body_field({})
                                        .u32_field(flags::PARAM_SELF | ends)
                                        .u32_field(static_cast<u32>(fn.self->modifier.get_raw())),
                                    fn.self->name)};
            if (fn.self->region) { name_region(added, *fn.self->region); }
            DISCARD(declare(name,
                            location_of(fn.self->name),
                            {.kind      = binding_kind::VALUE,
                             .value     = added,
                             .name_node = ast::node_id{fn.self->name},
                             .drops     = fn.self->modifier.is_value()},
                            bodyless));
            note_declared(ast::node_id{fn.self->name});
        }
        for (const auto& param : fn.parameters) {
            // A `type` is only known at compile time, and saying so spells every such one alike
            if (!param.is_comptime_written && param.spells_type()) {
                report(location_of(param.name),
                       sema::error::TYPE_PARAM_NOT_COMPTIME,
                       "A parameter of type 'type' must be written 'comptime {}: type'",
                       ast::parameter_name(ast_, param));
            }
            DISCARD(lower_param(param, 0, bodyless));
        }
        for (const auto& bound : fn.impl_bounds) {
            std::vector<ref> interfaces;
            for (const auto iface : bound.interfaces) {
                const auto named{type(iface)};
                // A parameter is a value, never an interface to bound another parameter by
                const auto inst{as_inst(named)};
                if (inst && out_.tag_of(*inst) == tag::param) {
                    record_reader param{out_, out_.data_of(*inst).pl.extra};
                    report(ast_.location_of(iface),
                           sema::error::TYPE_MISMATCH,
                           "an `impl` parameter bound must name an interface; '{}' is a parameter",
                           param.str_field());
                    continue;
                }
                interfaces.emplace_back(named);
            }
            for (const auto& region : bound.regions) {
                if (const auto found{resolve_region(region, region_use::BOUND)}) {
                    param_regions.emplace_back<type_bound>(
                        {.param = bound.param_index, .outlives = *found});
                }
            }
            impl_bounds.emplace_back(bound.param_index, std::move(interfaces));
        }
    }

    const auto                        ret{type_body(fn.explicit_return_type)};
    const auto                        where{where_bodies(fn.where_clause)};
    std::vector<std::vector<inst_id>> return_bound;
    auto needs{lower_region_bounds(fn.where_clause, fn.region_params, true)};
    std::ranges::move(param_regions, std::back_inserter(needs.types));
    for (const auto& region : fn.return_regions) {
        if (const auto found{resolve_region(region, region_use::BOUND)}) {
            needs.result.emplace_back(*found);
        }
    }
    for (const auto iface : fn.return_bound) {
        // An `impl Fn(...)` return constrains nothing a returned value is checked against
        if (iface.get_kind() == ast::explicit_type_kind::FUNCTION) { continue; }
        return_bound.emplace_back(type_body(iface));
    }
    std::vector<inst_id> attrs;
    lower_attributes(fn.attributes, stdx::none, attrs);
    if (decl) { lower_attributes(decl->attributes, true, attrs, true); }

    std::vector<inst_id> body;
    if (fn.body) {
        const auto& block{ast_.get_as<ast::block_stmt>(*fn.body)};
        const auto  statements{spliced(block.statements)};
        announce_later(statements);
        const body_guard guard{*this, body};

        // Cancelled before its first step, the frame still owns what it was called with
        if ((generator || async_fn) && defer_height() != 0) {
            std::vector<inst_id> cancel;
            {
                const body_guard in_cancel{*this, cancel};
                emit_defers(0, stdx::none);
            }
            DISCARD(add_pl(tag::gen_start, writer().body_field(cancel), id));
        }

        // An `n = e` capture is a name of the body's own, whose value comes from where it's made
        for (usize i{0}; i < fn.captures.size(); ++i) {
            const auto& entry{fn.captures[i]};
            if (!inits[i]) { continue; }
            const bool owned{entry.how == ast::closure_capture::mode::OWNED};
            auto&      current{*scopes_.back()};
            const auto slot{capture_slot_of(
                current, name_of(entry.name), {.owned = owned, .explicit_copy = !owned})};
            current.captures[slot].init        = inits[i];
            current.captures[slot].reads_value = true;
            const auto value{add_un(tag::capture, {}, slot, entry.name)};
            note_declared(entry.name);
            DISCARD(declare(name_of(entry.name),
                            location_of(entry.name),
                            {.kind            = binding_kind::VALUE,
                             .value           = value,
                             .name_node       = ast::node_id{entry.name},
                             .is_capture_copy = !owned}));
        }
        if (!block_statements(statements)) { emit_defers(0, stdx::none); }
    }

    check_uncopied_errdefers(0);
    const bool has_errdefer{functions_.back().has_errdefer};
    functions_.pop_back();
    auto captures{scopes_.back()->captures};
    auto copy{std::move(*scopes_.back())};
    pop_scope();

    u32 bits{0};
    if (fn.variadic) { bits |= flags::VARIADIC; }
    if (fn.is_extern) { bits |= flags::EXTERN_FN; }
    if (fn.is_type_expr) { bits |= flags::TYPE_EXPR; }
    if (fn.has_explicit_conv) { bits |= flags::EXPLICIT_CONV; }
    if (is_testing_fn(fn, decl)) { bits |= flags::TESTING; }
    if (!fn.body) { bits |= flags::BODYLESS; }
    if (has_errdefer) { bits |= flags::HAS_ERRDEFER; }
    if (generator) { bits |= flags::GENERATOR; }
    if (async_fn) { bits |= flags::ASYNC; }

    auto record{writer()};
    record.body_field(params)
        .body_field(ret)
        .body_field(body)
        .u32_field(static_cast<u32>(conv_of(fn, decl)))
        .u32_field(bits)
        .body_field(attrs)
        .count(impl_bounds.size());
    for (const auto& [param, interfaces] : impl_bounds) {
        record.u32_field(param).refs_field(interfaces);
    }
    write_where(record, where);
    record.count(return_bound.size());
    for (const auto& bound : return_bound) { record.body_field(bound); }
    const auto func{add_pl(tag::func, record, id)};
    out_.set_region_requirements(*as_inst(func), std::move(needs));
    if (regions.scope) {
        out_.set_declared_regions(*as_inst(func), *regions.scope);
        // A type constructor's regions belong to the type it makes, which may only hold pointers
        const bool makes_type{fn.explicit_return_type.get_token_type() ==
                              syntax::token_type_t::TYPE_TYPE};
        // A wrapper for defaults repeats the list, and names only some of it
        const bool stands_in{decl && ast::wrapped_name(name_of(decl->name)).has_value()};
        if (!makes_type && !stands_in) { report_unused_regions(regions.scope); }
    }
    in_field_type_ = outer_field;

    // A listed name the body never uses captures nothing
    for (const auto& entry : fn.captures) {
        const auto name{name_of(entry.name)};
        if (entry.init || copy.capture_index.contains(name)) { continue; }
        if (!lookup(name).is<lookup_hit>()) { continue; }
        report(location_of(entry.name),
               sema::error::ILLEGAL_CLOSURE_CAPTURE,
               "'{}' is listed in the capture clause, but the closure never uses it",
               name);
    }
    if (captures.empty()) { return func; }

    const auto outer{outer_captures(copy, id)};
    auto       closure{writer()};
    closure.ref_field(func);
    write_captures(closure, captures, outer);

    // The methods a receiver-only capture is called with, any of which may take `&mut self`
    std::vector<std::pair<u32, std::string_view>> receivers;
    for (u32 i{0}; i < captures.size(); ++i) {
        if (!captures[i].by_ref || !captures[i].receiver_only) { continue; }
        const auto methods{copy.receivers.find(captures[i].name)};
        if (methods == copy.receivers.end()) { continue; }
        for (const auto method : methods->second) { receivers.emplace_back(i, method); }
    }
    closure.count(receivers.size());
    for (const auto& [slot, method] : receivers) { closure.u32_field(slot).str_field(method); }
    note_copies(id, captures, decl);
    return add_pl(tag::closure, closure, id);
}

} // namespace ghoti::sema::astgen
