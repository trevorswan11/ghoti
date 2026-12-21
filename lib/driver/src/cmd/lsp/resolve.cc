#include "driver/cmd/lsp/resolve.hh"

#include <algorithm>
#include <cctype>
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

#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/ast/type.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/sema/declaration.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// Follows `path` from `start` through `builtin`, imports and aliases
[[nodiscard]] auto resolve_from(const mod::module_manager&        manager,
                                const mod::module_t&              start,
                                gsl::span<const std::string_view> path)
    -> stdx::option<found_declaration> {
    gsl::not_null<const mod::module_t*> from{&start};
    std::vector<std::string_view>       remaining{path.begin(), path.end()};
    ankerl::unordered_dense::set<gsl::not_null<const ast::decl_stmt*>> followed;
    while (!remaining.empty()) {
        const auto                          head{remaining.front()};
        const std::vector<std::string_view> rest{remaining.begin() + 1, remaining.end()};
        if (head == "builtin" && manager.has_builtin_module() &&
            &manager.builtin_module() != from.get()) {
            from      = &manager.builtin_module();
            remaining = rest;
            continue;
        }

        // The declaration or import the path's head names, if `from` has one
        stdx::option<const ast::decl_stmt&> named_decl;
        stdx::option<const mod::module_t&>  named_module;
        bool                                found{false};
        for (const auto root : from->ast.get_roots()) {
            if (const auto import_node{from->ast.get_as_opt<ast::import_stmt>(root)}) {
                const auto named{import_node->get_name(from->ast)};
                if (!named || named->second != head) { continue; }
                named_module = imported_module(manager, *from, *import_node);
                found        = true;
                break;
            }
            const auto decl{from->ast.get_as_opt<ast::decl_stmt>(root)};
            const auto name{decl && decl->value
                                ? from->ast.get_as_opt<ast::identifier_expr>(decl->name)
                                : stdx::none};
            if (!name || name->name != head) { continue; }
            named_decl = decl;
            found      = true;
            break;
        }
        if (!found) { return stdx::none; }
        if (!named_decl) {
            if (!named_module) { return stdx::none; }
            from      = &*named_module;
            remaining = rest;
            continue;
        }

        // An alias goes on from what it names; anything else ends the path
        auto aliased{path_of(from->ast, *named_decl->value)};
        if (!aliased) {
            if (!rest.empty()) { return stdx::none; }
            return found_declaration{.owner = from, .decl = &*named_decl};
        }
        if (!followed.insert(&*named_decl).second) { return stdx::none; }
        aliased->insert(aliased->end(), rest.begin(), rest.end());
        remaining = std::move(*aliased);
    }
    return stdx::none;
}

} // namespace

auto is_word_char(char c) -> bool { return std::isalnum(static_cast<u8>(c)) != 0 || c == '_'; }

auto path_of(const ast::AST& tree, ast::node_id expr)
    -> stdx::option<std::vector<std::string_view>> {
    if (const auto ident{tree.get_as_opt<ast::identifier_expr>(expr)}) {
        return std::vector{ident->name};
    }
    const auto dot{tree.get_as_opt<ast::dot_expr>(expr)};
    if (!dot) { return stdx::none; }
    auto       path{path_of(tree, dot->object)};
    const auto member{tree.get_as_opt<ast::identifier_expr>(dot->member)};
    if (!path || !member) { return stdx::none; }
    path->emplace_back(member->name);
    return path;
}

auto type_path_of(const ast::AST& tree, ast::explicit_type_id type)
    -> stdx::option<std::vector<std::string_view>> {
    // A named type is its identifier or `a.b` access itself
    if (const auto ident{tree.get_as_opt<ast::identifier_expr>(type)}) {
        return std::vector{ident->name};
    }
    if (const auto dot{tree.get_as_opt<ast::dot_expr>(type)}) {
        auto       path{path_of(tree, dot->object)};
        const auto member{tree.get_as_opt<ast::identifier_expr>(dot->member)};
        if (!path || !member) { return stdx::none; }
        path->emplace_back(member->name);
        return path;
    }
    const auto named{tree.get_as_opt<ast::explicit_expr_type>(type)};
    if (!named) { return stdx::none; }
    return path_of(tree, named->expr);
}

auto resolve_declaration(const mod::module_manager&        manager,
                         const mod::module_t&              from,
                         gsl::span<const std::string_view> path)
    -> stdx::option<found_declaration> {
    PROFILE_FUNCTION();
    return resolve_from(manager, from, path);
}

auto imported_module(const mod::module_manager& manager,
                     const mod::module_t&       from,
                     const ast::import_stmt&    import_node) -> stdx::option<const mod::module_t&> {
    if (const auto file{from.ast.get_as_opt<ast::string_expr>(import_node.payload)}) {
        if (import_node.is_c_header) {
            return manager.find_loaded_c_header(file->value, from.parent_path);
        }
        return manager.find_loaded((from.parent_path / file->value).lexically_normal());
    }
    const auto library{from.ast.get_as_opt<ast::identifier_expr>(import_node.payload)};
    if (!library) { return stdx::none; }
    return manager.find_loaded_library_module(library->name, from.parent_path);
}

auto statement_of(const sema::index::symbol_ref& symbol) -> stdx::option<found_declaration> {
    const auto declaration{sema::declaration_of(symbol)};
    if (!declaration || !declaration->owner || !declaration->decl) { return stdx::none; }
    const auto decl{declaration->owner->ast.get_as_opt<ast::decl_stmt>(*declaration->decl)};
    if (!decl) { return stdx::none; }
    return found_declaration{.owner = declaration->owner.get(), .decl = decl.get()};
}

auto aliased_function(const found_declaration& alias) -> stdx::option<found_declaration> {
    const auto& owner{*alias.owner};
    if (!alias.decl->value) { return stdx::none; }
    ast::node_id named{*alias.decl->value};
    if (const auto dot{owner.ast.get_as_opt<ast::dot_expr>(named)}) { named = dot->member; }
    const auto use{owner.index.of(named, owner)};
    const auto target{use && use->symbol ? statement_of(*use->symbol) : stdx::none};
    const bool callable{target && target->decl.get() != alias.decl.get() && target->decl->value &&
                        target->owner->ast.get_as_opt<ast::function_expr>(*target->decl->value)};
    return callable ? target : stdx::none;
}

auto interface_holding(const mod::module_t& owner, ast::node_id member)
    -> stdx::option<const ast::interface_expr&> {
    const auto is_member{[&](ast::identifier_handle name) {
        return ast::node_id{name}.get_index() == member.get_index();
    }};
    for (const auto id : owner.ast.nodes_of<ast::interface_expr>()) {
        const auto& iface{owner.ast.get_as<ast::interface_expr>(id)};
        const bool  holds{
            std::ranges::any_of(iface.methods, [&](const auto& m) { return is_member(m.name); }) ||
            std::ranges::any_of(iface.assoc_types,
                                [&](const auto& a) { return is_member(a.name); }) ||
            std::ranges::any_of(iface.assoc_consts,
                                [&](const auto& a) { return is_member(a.name); })};
        if (holds) { return iface; }
    }
    return stdx::none;
}

} // namespace ghoti::lsp
