#include "driver/cmd/lsp/relations.hh"

#include <filesystem>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/references.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

using sema::index::symbol;
using sema::index::symbol_kind;
using sema::index::symbol_ref;

// The name node an expression stands on: itself, a member access's member, or what's indexed
[[nodiscard]] auto named_by(const ast::AST& tree, ast::node_id expr) -> stdx::option<usize> {
    if (tree.get_as_opt<ast::identifier_expr>(expr)) { return expr.get_index(); }
    if (const auto dot{tree.get_as_opt<ast::dot_expr>(expr)}) { return dot->member.get_index(); }
    if (const auto implicit{tree.get_as_opt<ast::implicit_access_expr>(expr)}) {
        return implicit->member.get_index();
    }
    if (const auto index{tree.get_as_opt<ast::index_expr>(expr)}) {
        return named_by(tree, index->array);
    }
    return stdx::none;
}

[[nodiscard]] auto spelled(const mod::module_t& m, ast::node_id name) -> std::string_view {
    return m.ast.get_as<ast::identifier_expr>(name).name;
}

// The symbol a written type names first: `I` of `I`, `m.I` and `I(T)`
[[nodiscard]] auto head_symbol(const mod::module_manager& manager,
                               const mod::module_t&       m,
                               ast::explicit_type_id      type) -> stdx::option<symbol_ref> {
    const auto& tree{m.ast};
    auto        found{m.index.of(type, m)};
    if (const auto call{tree.get_as_opt<ast::call_expr>(type)}) {
        ast::node_id callee{call->function};
        if (const auto dot{tree.get_as_opt<ast::dot_expr>(callee)}) { callee = dot->member; }
        found = m.index.of(callee, m);
    }
    if (!found || !found->symbol) { return stdx::none; }
    return current_symbol(manager, *found->symbol);
}

// The name of the member `block` declares as `name`
[[nodiscard]] auto member_named(const mod::module_t&  m,
                                const ast::impl_stmt& block,
                                std::string_view      name) -> stdx::option<ast::node_id> {
    for (const auto member : block.members) {
        const auto decl{m.ast.get_as_opt<ast::decl_stmt>(member)};
        if (decl && spelled(m, decl->name) == name) { return ast::node_id{decl->name}; }
    }
    return stdx::none;
}

[[nodiscard]] auto declares_interface(const mod::module_t& m, const symbol& s) -> bool {
    const auto decl{s.decl ? m.ast.get_as_opt<ast::decl_stmt>(*s.decl) : stdx::none};
    return decl && decl->value && ast::node_id{*decl->value}.is<ast::interface_expr>();
}

[[nodiscard]] auto declares_function(const mod::module_t& m, const symbol& s) -> bool {
    const auto decl{s.decl ? m.ast.get_as_opt<ast::decl_stmt>(*s.decl) : stdx::none};
    return decl && decl->value && ast::node_id{*decl->value}.is<ast::function_expr>();
}

} // namespace

use_kinds::use_kinds(const mod::module_t& module) : module_{&module} {
    PROFILE_FUNCTION();
    const auto& tree{module.ast};
    const auto  note{[&](ankerl::unordered_dense::set<usize>& into, ast::node_id expr) {
        if (const auto name{named_by(tree, expr)}) { into.insert(*name); }
    }};
    for (const auto id : tree.all_nodes()) {
        if (const auto call{tree.get_as_opt<ast::call_expr>(id)}) {
            note(called_, call->function);
        } else if (const auto assign{tree.get_as_opt<ast::assignment_expr>(id)}) {
            note(written_, assign->lhs);
        } else if (const auto step{tree.get_as_opt<ast::step_expr>(id)}) {
            note(written_, step->operand);
        }
    }
}

auto use_kinds::of(const sema::index::occurrence& name) const -> use_kind {
    const auto node{name.node()};
    if (!node) { return use_kind::TYPE; }
    if (name.symbol && name.symbol->owner == module_ &&
        name.symbol->name.get_index() == node->get_index()) {
        return use_kind::DECLARATION;
    }
    if (called_.contains(node->get_index())) { return use_kind::CALL; }
    if (written_.contains(node->get_index())) { return use_kind::WRITE; }
    return use_kind::READ;
}

relation_index::relation_index(const mod::module_manager& manager) {
    PROFILE_FUNCTION();
    manager.each_module([&](const std::filesystem::path&, const mod::module_t& m) {
        for (const auto id : m.ast.nodes_of<ast::impl_stmt>()) {
            const auto& written{m.ast.get_as<ast::impl_stmt>(id)};
            // A negative impl implements nothing for either side to be listed under
            if (written.negative) { continue; }
            const impl_block block{
                .owner     = &m,
                .block     = id,
                .interface = written.interface_type.and_then(
                    [&](ast::explicit_type_id type) { return head_symbol(manager, m, type); }),
                .target = head_symbol(manager, m, written.target_type),
            };
            if (block.interface) { by_interface_[id_of(*block.interface)].emplace_back(block); }
            if (block.target) { by_target_[id_of(*block.target)].emplace_back(block); }
        }
    });
}

auto relation_index::impls_of(const symbol_ref& symbol) const -> gsl::span<const impl_block> {
    const auto found{by_interface_.find(id_of(symbol))};
    if (found == by_interface_.end()) { return {}; }
    return found->second;
}

auto relation_index::impls_for(const symbol_ref& symbol) const -> gsl::span<const impl_block> {
    const auto found{by_target_.find(id_of(symbol))};
    if (found == by_target_.end()) { return {}; }
    return found->second;
}

auto relation_index::implementations_of(const symbol_ref& symbol) const
    -> std::vector<located_span> {
    const auto& owner{*symbol.owner};
    const auto& table{owner.index.symbols()};
    const auto  declared{table.find(symbol.name)};
    if (!declared) { return {}; }

    std::vector<located_span> found;
    if (declares_interface(owner, *declared)) {
        for (const auto& block : impls_of(symbol)) {
            const auto& tree{block.owner->ast};
            const auto  target{tree.get_as<ast::impl_stmt>(block.block).target_type};
            found.emplace_back(located_span{
                block.owner->path, {tree.location_of(target), tree.end_location_of(target)}});
        }
        return found;
    }

    for (const auto& member : implementing_members(symbol)) {
        found.emplace_back(location_of(member));
    }
    return found;
}

auto relation_index::implementing_members(const symbol_ref& symbol) const
    -> std::vector<symbol_ref> {
    const auto& owner{*symbol.owner};
    const auto& table{owner.index.symbols()};
    const auto  declared{table.find(symbol.name)};
    const auto  iface{declared ? table.container(*declared) : stdx::none};
    if (!declared || declared->kind != symbol_kind::INTERFACE_MEMBER || !iface) { return {}; }

    // An interface's member is implemented by the member each of its blocks gives that name
    std::vector<symbol_ref> found;
    const auto              name{spelled(owner, symbol.name)};
    for (const auto& block : impls_of(symbol_ref{.owner = &owner, .name = iface->name})) {
        const auto& m{*block.owner};
        const auto  member{member_named(m, m.ast.get_as<ast::impl_stmt>(block.block), name)};
        if (member) { found.emplace_back(symbol_ref{.owner = &m, .name = *member}); }
    }
    return found;
}

auto interface_member_of(const mod::module_manager& manager, const symbol_ref& symbol)
    -> stdx::option<symbol_ref> {
    const auto& m{*symbol.owner};
    for (const auto id : m.ast.nodes_of<ast::impl_stmt>()) {
        const auto& block{m.ast.get_as<ast::impl_stmt>(id)};
        const auto  member{member_named(m, block, spelled(m, symbol.name))};
        if (!member || member->get_index() != symbol.name.get_index() || !block.interface_type) {
            continue;
        }

        const auto iface{head_symbol(manager, m, *block.interface_type)};
        if (!iface) { return stdx::none; }
        const auto& table{iface->owner->index.symbols()};
        const auto  declared{table.find(iface->name)};
        if (!declared) { return stdx::none; }
        for (const auto required : table.children(*declared)) {
            if (required->kind == symbol_kind::INTERFACE_MEMBER &&
                spelled(*iface->owner, required->name) == spelled(m, symbol.name)) {
                return symbol_ref{.owner = iface->owner, .name = required->name};
            }
        }
        return stdx::none;
    }
    return stdx::none;
}

auto callers_of(const mod::module_manager& manager,
                const reference_index&     references,
                const symbol_ref&          symbol) -> std::vector<call_site> {
    PROFILE_FUNCTION();
    // A file's use kinds are read once, however many of the calls it holds
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, use_kinds> kinds;
    std::vector<call_site>                                                       calls;
    for (const auto& use : references.uses_of(symbol)) {
        const auto m{manager.find_loaded(use.path)};
        const auto name{m ? m->index.at(use.span.start) : stdx::none};
        if (!name) { continue; }
        const auto& of{kinds.try_emplace(m.get(), *m).first->second};
        if (of.of(*name) != use_kind::CALL) { continue; }

        // The call is written in the function around it, not in a local it initializes
        const auto& table{m->index.symbols()};
        auto        around{table.enclosing(use.span.start)};
        while (around && !declares_function(*m, *around) && table.container(*around)) {
            around = table.container(*around);
        }
        calls.emplace_back(call_site{
            .at     = use,
            .caller = around.transform(
                [&](const auto& s) { return symbol_ref{.owner = m.get(), .name = s.name}; }),
        });
    }
    return calls;
}

} // namespace ghoti::lsp
