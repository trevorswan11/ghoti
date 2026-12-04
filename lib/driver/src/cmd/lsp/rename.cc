#include "driver/cmd/lsp/rename.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/keywords.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// What a declared name is, as far as renaming it goes
enum class name_role : u8 {
    RENAMEABLE,
    TYPE,
    TYPE_CONSTRUCTOR,
    GENERIC_PARAMETER,
    FIELD,
    VARIANT,
    INTERFACE_MEMBER,
    MEMBER,
    IMPORT,
    LABEL,
    UNKNOWN,
};

// The roles whose uses the index doesn't all record yet, so a rename would leave some behind
[[nodiscard]] auto refusal_for(name_role role) -> stdx::option<std::string_view> {
    switch (role) {
    case name_role::RENAMEABLE:        return stdx::none;
    case name_role::TYPE:              return "a type";
    case name_role::TYPE_CONSTRUCTOR:  return "a type constructor";
    case name_role::GENERIC_PARAMETER: return "a generic parameter";
    case name_role::FIELD:             return "a field";
    case name_role::VARIANT:           return "an enum variant";
    case name_role::INTERFACE_MEMBER:  return "an interface member";
    case name_role::MEMBER:            return "a member of a type or impl";
    case name_role::IMPORT:            return "an import alias";
    case name_role::LABEL:             return "a label";
    case name_role::UNKNOWN:           return "this symbol";
    }
    return "this symbol";
}

// Ids carry their tag token too, so a node is known by its index
[[nodiscard]] auto same_node(ast::node_id a, ast::node_id b) -> bool {
    return a.get_index() == b.get_index();
}

[[nodiscard]] auto is_type_valued(const mod::module_t& owner, ast::node_id name) -> bool {
    const auto type{owner.get_sema_type_opt(name)};
    return type && type->get_kind() == sema::type_kind::TYPE;
}

template <typename Members>
[[nodiscard]] auto lists_member(const Members& members, ast::node_id decl) -> bool {
    return std::ranges::any_of(members,
                               [&](const auto& m) { return same_node(ast::node_id{m}, decl); });
}

template <typename Groups>
[[nodiscard]] auto groups_member(const Groups& groups, ast::node_id decl) -> bool {
    return std::ranges::any_of(groups, [&](const auto& group) {
        return std::ranges::any_of(group.arms,
                                   [&](const auto& arm) { return lists_member(arm.items, decl); });
    });
}

template <typename Fields>
[[nodiscard]] auto names_field(const Fields& fields, ast::node_id name) -> bool {
    return std::ranges::any_of(
        fields, [&](const auto& f) { return same_node(ast::node_id{f.name}, name); });
}

template <typename Groups>
[[nodiscard]] auto groups_field(const Groups& groups, ast::node_id name) -> bool {
    return std::ranges::any_of(groups, [&](const auto& group) {
        return std::ranges::any_of(group.arms,
                                   [&](const auto& arm) { return names_field(arm.items, name); });
    });
}

// Whether `decl` is declared in a struct, union, enum or impl body rather than at the top level or
// in a function
[[nodiscard]] auto is_member(const ast::AST& tree, ast::node_id decl) -> bool {
    for (const auto id : tree.nodes_of<ast::struct_expr>()) {
        const auto& st{tree.get_as<ast::struct_expr>(id)};
        if (lists_member(st.members, decl) || groups_member(st.member_cfg_groups, decl)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::union_expr>()) {
        const auto& un{tree.get_as<ast::union_expr>(id)};
        if (lists_member(un.members, decl) || groups_member(un.member_cfg_groups, decl)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::enum_expr>()) {
        const auto& en{tree.get_as<ast::enum_expr>(id)};
        if (lists_member(en.members, decl) || groups_member(en.member_cfg_groups, decl)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) {
        if (lists_member(tree.get_as<ast::impl_stmt>(id).members, decl)) { return true; }
    }
    return false;
}

[[nodiscard]] auto declared_role(const mod::module_t& owner, ast::node_id decl_id) -> name_role {
    const auto& tree{owner.ast};
    const auto& decl{tree.get_as<ast::decl_stmt>(decl_id)};
    if (is_member(tree, decl_id)) { return name_role::MEMBER; }
    if (decl.value) {
        const ast::node_id value{*decl.value};
        if (value.any<ast::struct_expr,
                      ast::union_expr,
                      ast::enum_expr,
                      ast::interface_expr,
                      ast::type_expr>()) {
            return name_role::TYPE;
        }
        if (const auto fn{tree.get_as_opt<ast::function_expr>(value)};
            fn && fn->explicit_return_type.get_token_type() == syntax::token_type_t::TYPE_TYPE) {
            return name_role::TYPE_CONSTRUCTOR;
        }
    }
    return is_type_valued(owner, ast::node_id{decl.name}) ? name_role::TYPE : name_role::RENAMEABLE;
}

template <typename Params>
[[nodiscard]] auto parameter_role(const mod::module_t& owner,
                                  const Params&        params,
                                  ast::node_id         name) -> stdx::option<name_role> {
    for (const auto& param : params) {
        if (!same_node(ast::node_id{param.name}, name)) { continue; }
        return param.spells_type() || is_type_valued(owner, name) ? name_role::GENERIC_PARAMETER
                                                                  : name_role::RENAMEABLE;
    }
    return stdx::none;
}

// Classifies the declared name `name` by finding what declares it
[[nodiscard]] auto role_of(const mod::module_t& owner, ast::node_id name) -> name_role {
    const auto& tree{owner.ast};
    for (const auto id : tree.nodes_of<ast::decl_stmt>()) {
        if (same_node(ast::node_id{tree.get_as<ast::decl_stmt>(id).name}, name)) {
            return declared_role(owner, id);
        }
    }
    for (const auto id : tree.nodes_of<ast::function_expr>()) {
        if (const auto role{
                parameter_role(owner, tree.get_as<ast::function_expr>(id).parameters, name)}) {
            return *role;
        }
    }
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) {
        if (const auto role{
                parameter_role(owner, tree.get_as<ast::impl_stmt>(id).impl_params, name)}) {
            return *role;
        }
    }
    for (const auto id : tree.nodes_of<ast::struct_expr>()) {
        const auto& st{tree.get_as<ast::struct_expr>(id)};
        if (names_field(st.fields, name) || groups_field(st.cfg_groups, name)) {
            return name_role::FIELD;
        }
    }
    for (const auto id : tree.nodes_of<ast::union_expr>()) {
        const auto& un{tree.get_as<ast::union_expr>(id)};
        if (names_field(un.fields, name) || groups_field(un.cfg_groups, name)) {
            return name_role::FIELD;
        }
    }
    for (const auto id : tree.nodes_of<ast::enum_expr>()) {
        const auto& en{tree.get_as<ast::enum_expr>(id)};
        if (names_field(en.enumerations, name) || groups_field(en.cfg_groups, name)) {
            return name_role::VARIANT;
        }
    }
    for (const auto id : tree.nodes_of<ast::interface_expr>()) {
        const auto& in{tree.get_as<ast::interface_expr>(id)};
        if (names_field(in.assoc_types, name) || names_field(in.assoc_consts, name) ||
            names_field(in.methods, name)) {
            return name_role::INTERFACE_MEMBER;
        }
    }
    for (const auto id : tree.nodes_of<ast::import_stmt>()) {
        const auto& import{tree.get_as<ast::import_stmt>(id)};
        if (import.alias && same_node(ast::node_id{*import.alias}, name)) {
            return name_role::IMPORT;
        }
    }
    for (const auto id : tree.nodes_of<ast::label_expr>()) {
        const auto& label{tree.get_as<ast::label_expr>(id)};
        if (label.name && same_node(ast::node_id{*label.name}, name)) { return name_role::LABEL; }
    }

    // Anything else that declares a name is a capture, which only expressions use
    return name_role::RENAMEABLE;
}

// The module `path` is the source of, the `builtin` module excluded
[[nodiscard]] auto module_at(const mod::module_manager& manager, const std::filesystem::path& path)
    -> stdx::option<const mod::module_t&> {
    for (const auto& [module_path, mod] : manager) {
        if (module_path == path) { return *mod; }
    }
    return stdx::none;
}

} // namespace

auto rename_target_at(const mod::module_manager& manager,
                      const mod::module_t&       module,
                      source_location            target,
                      const editable_file& may_edit) -> stdx::result<rename_target, std::string> {
    PROFILE_FUNCTION();
    const auto id{identifier_at(module, target)};
    const auto definition{definition_location_at(module, target)};
    if (!id || !definition) { return stdx::err{std::string{"There's no symbol to rename here"}}; }

    if (manager.has_builtin_module() && manager.builtin_module().path == definition->path) {
        return stdx::err{std::string{"It's declared in the compiler's builtin module"}};
    }
    const auto owner{module_at(manager, definition->path)};
    const auto name{owner ? identifier_at(*owner, definition->span.start) : stdx::none};
    if (!owner || !name) { return stdx::err{std::string{"Renaming this symbol isn't supported"}}; }

    if (const auto what{refusal_for(role_of(*owner, *name))}) {
        return stdx::err{fmt::format("Renaming {} isn't supported yet, since the language server "
                                     "doesn't find all of its uses",
                                     *what)};
    }

    rename_target out{
        .name       = std::string{owner->ast.get_as<ast::identifier_expr>(*name).name},
        .origin     = {module.ast.location_of(*id), module.ast.end_location_of(*id)},
        .definition = *definition,
        .references = find_references(manager, *definition),
    };
    if (!may_edit(out.definition.path)) {
        return stdx::err{fmt::format("'{}' is declared outside the workspace", out.name)};
    }
    for (const auto& ref : out.references) {
        if (!may_edit(ref.path)) {
            return stdx::err{fmt::format("'{}' is used outside the workspace", out.name)};
        }
    }
    return out;
}

auto invalid_new_name(std::string_view name) -> stdx::option<std::string> {
    if (name.empty()) { return std::string{"The new name is empty"}; }
    if (syntax::identifier_needs_raw(name)) {
        return fmt::format("'{}' isn't an identifier, or is a keyword", name);
    }
    return stdx::none;
}

} // namespace ghoti::lsp
