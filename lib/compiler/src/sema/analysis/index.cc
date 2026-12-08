#include <concepts>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/side_tables.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::analysis {

namespace {

// The identifier a source names: itself, a declaration's name, or a member access's member.
// `through_call` also takes a method call's member, which names what the call reaches
[[nodiscard]] auto named_identifier(const mod::module_t& m, const source& src, bool through_call)
    -> stdx::option<ast::node_id> {
    // A source from another module's AST is a compiler bug, and names nothing here
    const auto sizes{m.ast.get_pool_sizes()};
    const bool in_module{src.visit([&](auto id) {
        if constexpr (std::same_as<decltype(id), ast::node_id>) {
            return id.get_index() < sizes.nodes_size;
        } else {
            return id.get_index() < sizes.types_size;
        }
    })};
    ASSERT(in_module, "an indexed source belongs to the module being indexed");
    if (!in_module) { return stdx::none; }

    // A type written `m.T` names its member
    if (const auto type{src.as_opt<ast::explicit_type_id>()}) {
        const auto dot{m.ast.get_as_opt<ast::dot_expr>(*type)};
        return dot ? stdx::option<ast::node_id>{ast::node_id{dot->member}} : stdx::none;
    }

    const auto written{src.as_opt<ast::node_id>()};
    if (!written) { return stdx::none; }
    stdx::option<ast::node_id> node{*written};
    if (const auto call{m.ast.get_as_opt<ast::call_expr>(*node)}; call && through_call) {
        node = ast::node_id{call->function};
    }
    if (const auto stmt{m.ast.get_as_opt<ast::decl_stmt>(*node)}) {
        return ast::node_id{stmt->name};
    }
    if (const auto dot{m.ast.get_as_opt<ast::dot_expr>(*node)}) {
        return ast::node_id{dot->member};
    }
    if (const auto implicit{m.ast.get_as_opt<ast::implicit_access_expr>(*node)}) {
        return ast::node_id{implicit->member};
    }
    if (const auto import{m.ast.get_as_opt<ast::import_stmt>(*node)}) {
        return import->get_name(m.ast).transform(
            [](const auto& named) { return ast::node_id{named.first}; });
    }
    if (m.ast.get_as_opt<ast::identifier_expr>(*node)) { return *node; }
    return stdx::none;
}

[[nodiscard]] auto name_span(const mod::module_t& m, ast::node_id name) -> located_span {
    return located_span{m.path, {m.ast.location_of(name), m.ast.end_location_of(name)}};
}

} // namespace

auto analyzer::note_type(inst_id inst, const operand& value) -> void {
    note_type_at(src_of(inst), value);
}

auto analyzer::note_type_at(const source& src, const operand& value) -> void {
    if (!comp_.owns(u_)) { return; }
    auto&      m{*u_.source};
    const auto name{named_identifier(m, src, false)};
    if (!name) { return; }

    // A module hovers as the module it names
    if (const auto imported{value.as_opt<module_ref>()}) {
        DISCARD(m.set_sema_type_if(*name, comp_.ctx().get_module(*imported->target->source)));
        return;
    }

    // Nothing hovers over a generic, or a value still waiting for its type, like an untyped
    // `let mut` before the store that types it
    if (const auto slot{value.as_opt<place>()}; slot && !slot->address.type) { return; }
    if (const auto slot{value.as_opt<comptime_place>()};
        slot && slot->path.empty() && !comp_.alloc_at(*slot).type) {
        return;
    }
    if (value.is<generic_ref>() || value.is<anon_init>() || value.is<cast_ref>() ||
        value.is<implicit_call>() || value.is<implicit_unwrap>() || value.is<slice_literal>() ||
        value.is<pack_ref>()) {
        return;
    }

    // A member access is found under the cursor, `.len` too though it declares nothing
    if (const auto node{src.as_opt<ast::node_id>()};
        comp_.indexing(u_) && node && m.ast.get_as_opt<ast::dot_expr>(*node)) {
        m.add_identifier_position(*name);
    }

    // A generic body's first instance stands for the others
    DISCARD(m.set_sema_type_if(*name, type_of(value)));
}

auto analyzer::note_resolved_member(const source& src, const operand& member) -> void {
    if (!comp_.indexing(u_)) { return; }
    auto&      m{*u_.source};
    const auto name{named_identifier(m, src, true)};
    // `.name` hovered first as the literal it's written as, so its member's type replaces that
    if (name) { m.set_sema_type(*name, type_of(member)); }
}

auto analyzer::note_member(const source&                       src,
                           mod::module_t&                      owner,
                           ast::node_id                        name,
                           stdx::option<ast::node_id>          decl,
                           stdx::option<ast::explicit_type_id> annotation,
                           stdx::option<sema::type&>           type) -> void {
    if (!comp_.indexing(u_)) { return; }
    auto&      m{*u_.source};
    const auto member{named_identifier(m, src, true)};
    if (!member) { return; }
    auto definition{name_span(owner, name)};
    definition.span = comp_.current_span(owner, definition.span);
    m.set_identifier_definition(*member, std::move(definition));
    m.add_identifier_position(*member);
    if (decl || annotation) {
        m.set_identifier_declaration(
            *member,
            sema::declaration_ref{.owner = &owner, .decl = decl, .annotation = annotation});
    }
    if (type) { DISCARD(m.set_sema_type_if(*member, *type)); }
}

auto analyzer::note_member_decl(const source& src, const unit& owner, decl_id decl) -> void {
    if (!comp_.indexing(u_)) { return; }
    const auto& d{owner.uir->decl_at(decl)};
    if (!d.node) { return; }
    const auto stmt{owner.source->ast.get_as_opt<ast::decl_stmt>(*d.node)};
    if (!stmt) { return; }
    note_member(src, *owner.source, ast::node_id{stmt->name}, d.node, stdx::none, stdx::none);
}

auto analyzer::note_declared_name(ast::node_id name, sema::type& type) -> void {
    if (!comp_.indexing(u_)) { return; }
    auto& m{*u_.source};
    m.add_identifier_position(name);
    DISCARD(m.set_sema_type_if(name, type));
}

auto analyzer::note_field(const source& src, sema::type& type, usize index) -> void {
    if (!comp_.indexing(u_)) { return; }
    if (const auto st{type.get_data().as_opt<sema::types::struct_t>()};
        st && index < st->ast_fields.size()) {
        const auto& field{st->ast_fields[index]};
        note_member(src,
                    st->enclosing,
                    ast::node_id{field.name},
                    stdx::none,
                    field.explicit_type,
                    st->type_at(index));
    } else if (const auto ut{type.get_data().as_opt<sema::types::union_t>()};
               ut && index < ut->ast_fields.size()) {
        const auto& field{ut->ast_fields[index]};
        note_member(src,
                    ut->enclosing,
                    ast::node_id{field.name},
                    stdx::none,
                    field.explicit_type,
                    ut->type_at(index));
    }
}

} // namespace ghoti::sema::analysis
