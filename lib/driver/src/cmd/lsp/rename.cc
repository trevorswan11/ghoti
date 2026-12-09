#include "driver/cmd/lsp/rename.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/string_utils.hh"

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

// Whether `decl` is in an aggregate or impl body rather than at the top level or in a function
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

[[nodiscard]] auto binds(const stdx::option<ast::capture_t>& capture, ast::node_id name) -> bool {
    return capture && same_node(ast::node_id{capture->payload}, name);
}

// Whether `name` is bound by a loop, `if`, `while`, `match` arm, pattern or `errdefer` capture
[[nodiscard]] auto is_capture(const ast::AST& tree, ast::node_id name) -> bool {
    for (const auto id : tree.nodes_of<ast::for_loop_expr>()) {
        const auto& loop{tree.get_as<ast::for_loop_expr>(id)};
        if (std::ranges::any_of(loop.captures, [&](const auto& capture) {
                return same_node(ast::node_id{capture.payload}, name);
            })) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::if_expr>()) {
        const auto& branch{tree.get_as<ast::if_expr>(id)};
        if (binds(branch.payload_capture, name) || binds(branch.else_capture, name)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::while_loop_expr>()) {
        const auto& loop{tree.get_as<ast::while_loop_expr>(id)};
        if (binds(loop.payload_capture, name) || binds(loop.else_capture, name)) { return true; }
    }
    for (const auto id : tree.nodes_of<ast::match_expr>()) {
        const auto& match{tree.get_as<ast::match_expr>(id)};
        if (std::ranges::any_of(match.arms,
                                [&](const auto& arm) { return binds(arm.capture, name); })) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::capture_pattern_expr>()) {
        if (same_node(ast::node_id{tree.get_as<ast::capture_pattern_expr>(id).capture.payload},
                      name)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::bound_pattern_expr>()) {
        if (same_node(ast::node_id{tree.get_as<ast::bound_pattern_expr>(id).capture.payload},
                      name)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::errdefer_stmt>()) {
        const auto& deferred{tree.get_as<ast::errdefer_stmt>(id)};
        if (deferred.capture && same_node(ast::node_id{*deferred.capture}, name)) { return true; }
    }
    return false;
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
        // `import std;` names its module without an alias
        const auto imported{tree.get_as<ast::import_stmt>(id).get_name(tree)};
        if (imported && same_node(ast::node_id{imported->first}, name)) {
            return name_role::IMPORT;
        }
    }
    for (const auto id : tree.nodes_of<ast::label_expr>()) {
        const auto& label{tree.get_as<ast::label_expr>(id)};
        if (label.name && same_node(ast::node_id{*label.name}, name)) { return name_role::LABEL; }
    }

    // A capture binds a value that only expressions use. Anything like `.len` on a slice is unknown
    return is_capture(tree, name) ? name_role::RENAMEABLE : name_role::UNKNOWN;
}

// Whether the text of `condition` holds `name` as a whole word
[[nodiscard]] auto mentions(const mod::module_t& m, ast::node_id condition, std::string_view name)
    -> bool {
    const auto start{offset_of(m.source, m.ast.location_of(condition))};
    const auto written{stdx::string::substr(
        m.source, start, offset_of(m.source, m.ast.end_location_of(condition)) - start)};
    for (auto at{written.find(name)}; at != std::string_view::npos;
         at = written.find(name, at + 1)) {
        const auto before{at == 0 || !string_utils::is_word(written[at - 1])};
        const auto end{at + name.size()};
        const auto after{end == written.size() || !string_utils::is_word(written[end])};
        if (before && after) { return true; }
    }
    return false;
}

template <typename Groups>
[[nodiscard]] auto
groups_mention(const mod::module_t& m, const Groups& groups, std::string_view name) -> bool {
    return std::ranges::any_of(groups, [&](const auto& group) {
        return std::ranges::any_of(group.arms, [&](const auto& arm) {
            return arm.predicate && mentions(m, ast::node_id{*arm.predicate}, name);
        });
    });
}

// Whether a `@cfg` or `@cfgValue` condition in `m` names `name`
[[nodiscard]] auto module_names_in_cfg(const mod::module_t& m, std::string_view name) -> bool {
    const auto& tree{m.ast};
    for (const auto id : tree.nodes_of<ast::cfg_stmt>()) {
        for (const auto& arm : tree.get_as<ast::cfg_stmt>(id).arms) {
            if (arm.predicate && mentions(m, ast::node_id{*arm.predicate}, name)) { return true; }
        }
    }
    for (const auto id : tree.nodes_of<ast::cfg_value_expr>()) {
        const auto& value{tree.get_as<ast::cfg_value_expr>(id)};
        if (value.predicate && mentions(m, ast::node_id{*value.predicate}, name)) { return true; }
        for (const auto& guard : value.guards) {
            if (std::ranges::any_of(guard.predicates, [&](const auto& predicate) {
                    return mentions(m, ast::node_id{predicate}, name);
                })) {
                return true;
            }
        }
    }
    for (const auto id : tree.nodes_of<ast::struct_expr>()) {
        const auto& st{tree.get_as<ast::struct_expr>(id)};
        if (groups_mention(m, st.cfg_groups, name) ||
            groups_mention(m, st.member_cfg_groups, name)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::union_expr>()) {
        const auto& un{tree.get_as<ast::union_expr>(id)};
        if (groups_mention(m, un.cfg_groups, name) ||
            groups_mention(m, un.member_cfg_groups, name)) {
            return true;
        }
    }
    for (const auto id : tree.nodes_of<ast::enum_expr>()) {
        const auto& en{tree.get_as<ast::enum_expr>(id)};
        if (groups_mention(m, en.cfg_groups, name) ||
            groups_mention(m, en.member_cfg_groups, name)) {
            return true;
        }
    }
    return false;
}

// The same over every module. AstGen evaluates those before Sema, so the index records none
[[nodiscard]] auto named_in_cfg(const mod::module_manager& manager, std::string_view name) -> bool {
    auto named{false};
    manager.each_module([&](const std::filesystem::path&, const mod::module_t& m) {
        named = named || module_names_in_cfg(m, name);
    });
    return named;
}

// The module `path` is the source of, the `builtin` module excluded
[[nodiscard]] auto module_at(const mod::module_manager& manager, const std::filesystem::path& path)
    -> stdx::option<const mod::module_t&> {
    const auto found{manager.find_loaded(path)};
    if (!found || (manager.has_builtin_module() && found.get() == &manager.builtin_module())) {
        return stdx::none;
    }
    return found;
}

} // namespace

auto rename_target_at(const mod::module_manager& manager,
                      const reference_index&     references,
                      const mod::module_t&       module,
                      source_location            target,
                      const editable_file& may_edit) -> stdx::result<rename_target, std::string> {
    PROFILE_FUNCTION();
    const auto origin{name_at(module, target)};
    const auto definition{definition_location_at(manager, module, target)};
    if (!origin || !definition) {
        return stdx::err{std::string{"There's no symbol to rename here"}};
    }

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

    const auto& spelled{owner->ast.get_as<ast::identifier_expr>(*name).name};
    if (named_in_cfg(manager, spelled)) {
        return stdx::err{
            fmt::format("'{}' is named in an `@cfg` condition, whose uses the language "
                        "server doesn't find yet",
                        spelled)};
    }

    rename_target out{
        .name       = std::string{owner->ast.get_as<ast::identifier_expr>(*name).name},
        .origin     = origin->span,
        .definition = *definition,
        .references = {},
    };
    if (const auto symbol{symbol_at(manager, module, target)}) {
        out.references.assign_range(references.uses_of(*symbol));
    }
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
