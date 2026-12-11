#include "driver/cmd/lsp/rename.hh"

#include <algorithm>
#include <filesystem>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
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

// The identifier around `target` in `source`
[[nodiscard]] auto word_at(std::string_view source, source_location target) -> std::string_view {
    auto start{offset_of(source, target)};
    auto end{start};
    while (start > 0 && string_utils::is_word(source[start - 1])) { --start; }
    while (end < source.size() && string_utils::is_word(source[end])) { ++end; }
    return source.substr(start, end - start);
}

// The name a symbol's node spells
[[nodiscard]] auto spelling(const mod::module_t& m, ast::node_id name) -> std::string_view {
    return m.ast.get_as<ast::identifier_expr>(name).name;
}

// The symbols a rename changes together
[[nodiscard]] auto family_of(const mod::module_manager&     manager,
                             const relation_index&          relations,
                             const sema::index::symbol_ref& symbol)
    -> std::vector<sema::index::symbol_ref> {
    const auto root{interface_member_of(manager, symbol).value_or(symbol)};
    auto       members{relations.implementing_members(root)};
    if (members.empty()) { return {symbol}; }
    members.insert(members.begin(), root);
    return members;
}

// The `impl` block whose members declare the name `name`
[[nodiscard]] auto impl_declaring(const mod::module_t& m, ast::node_id name)
    -> stdx::option<const ast::impl_stmt&> {
    for (const auto id : m.ast.nodes_of<ast::impl_stmt>()) {
        const auto& block{m.ast.get_as<ast::impl_stmt>(id)};
        for (const auto member : block.members) {
            const auto decl{m.ast.get_as_opt<ast::decl_stmt>(member)};
            if (decl && same_node(ast::node_id{decl->name}, name)) { return block; }
        }
    }
    return stdx::none;
}

// The symbols sharing a namespace with `member`
[[nodiscard]] auto siblings_of(const relation_index&          relations,
                               const sema::index::symbol_ref& member)
    -> std::vector<sema::index::symbol_ref> {
    const auto& m{*member.owner};
    const auto& table{m.index.symbols()};
    const auto  declared{table.find(member.name)};
    if (!declared) { return {}; }
    std::vector<sema::index::symbol_ref> out;
    const auto                           add{[&](const mod::module_t& owner, ast::node_id name) {
        out.emplace_back<sema::index::symbol_ref>({.owner = &owner, .name = name});
    }};
    const auto                           add_type{[&](const sema::index::symbol_ref& type) {
        const auto& home{*type.owner};
        if (const auto held{home.index.symbols().find(type.name)}) {
            for (const auto child : home.index.symbols().children(*held)) {
                add(home, child->name);
            }
        }
        for (const auto& impl : relations.impls_for(type)) {
            for (const auto decl_id : impl.owner->ast.get_as<ast::impl_stmt>(impl.block).members) {
                const auto decl{impl.owner->ast.get_as_opt<ast::decl_stmt>(decl_id)};
                if (decl) { add(*impl.owner, ast::node_id{decl->name}); }
            }
        }
    }};

    // An impl's method shares the namespace of the type it's written for
    if (const auto block{impl_declaring(m, member.name)}) {
        const auto use{m.index.of(block->target_type, m)};
        if (use && use->symbol) { add_type(*use->symbol); }
        for (const auto decl_id : block->members) {
            if (const auto decl{m.ast.get_as_opt<ast::decl_stmt>(decl_id)}) {
                add(m, ast::node_id{decl->name});
            }
        }
        return out;
    }

    const auto holder{table.container(*declared)};
    for (const auto& other : table.all()) {
        const bool same_scope{declared->scope && other.scope == declared->scope};
        const bool same_holder{!declared->scope && !other.scope &&
                               other.container == declared->container};
        if (same_scope || same_holder) { add(m, other.name); }
    }
    if (holder && !declared->scope) { add_type({.owner = &m, .name = holder->name}); }
    return out;
}

// The member names a node is written as: after a `.`, in an initializer entry, or a field's own
class member_names {
  public:
    [[nodiscard]] auto contains(const mod::module_t& m, ast::node_id name) -> bool {
        auto [slot, fresh]{held_.try_emplace(&m)};
        if (fresh) {
            for (const auto id : m.ast.nodes_of<ast::dot_expr>()) {
                slot->second.insert(m.ast.get_as<ast::dot_expr>(id).member.get_index());
            }
            for (const auto id : m.ast.nodes_of<ast::implicit_access_expr>()) {
                slot->second.insert(m.ast.get_as<ast::implicit_access_expr>(id).member.get_index());
            }
        }
        return slot->second.contains(name.get_index());
    }

  private:
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>,
                                 ankerl::unordered_dense::set<usize>>
        held_;
};

// The symbols a bare name at `at` can reach
[[nodiscard]] auto reachable_at(const mod::module_t& m, source_location at)
    -> std::vector<gsl::not_null<const sema::index::symbol*>> {
    const auto& table{m.index.symbols()};
    auto        visible{table.visible_at(m, at)};
    std::erase_if(visible, [&](const auto s) {
        const auto holder{table.container(*s)};
        if (s->scope || !holder || !holder->decl) { return false; }
        const auto& tree{m.ast};
        return at < tree.location_of(*holder->decl) || tree.end_location_of(*holder->decl) <= at;
    });
    return visible;
}

// Where the doc comment lines above and beside the declaration starting at `start` are
auto doc_lines_at(const ankerl::unordered_dense::set<usize>& doc_lines,
                  source_location                            start,
                  ankerl::unordered_dense::set<usize>&       into) -> void {
    if (doc_lines.contains(start.line)) { into.insert(start.line); }
    for (auto line{start.line}; line > 0 && doc_lines.contains(line - 1); --line) {
        into.insert(line - 1);
    }
}

// The old name inside backticks on the given lines, whole words only
auto backticked_in(const mod::module_t&                       m,
                   const ankerl::unordered_dense::set<usize>& lines,
                   std::string_view                           old_name,
                   std::vector<located_span>&                 into) -> void {
    const std::string_view source{m.source};
    for (const auto line : lines) {
        const auto start{m.source.offset_of({line, 0})};
        const auto end{std::min(source.find('\n', start), source.size())};
        const auto text{source.substr(start, end - start)};
        bool       inside{false};
        for (usize i{0}; i < text.size(); ++i) {
            if (text[i] == '`') {
                inside = !inside;
                continue;
            }
            const bool at_word{inside && text.substr(i).starts_with(old_name) &&
                               (i == 0 || !string_utils::is_word(text[i - 1])) &&
                               (i + old_name.size() >= text.size() ||
                                !string_utils::is_word(text[i + old_name.size()]))};
            if (!at_word) { continue; }
            into.emplace_back<located_span>(
                {.path = m.path, .span = {{line, i}, {line, i + old_name.size()}}});
            i += old_name.size() - 1;
        }
    }
}

// The backticked mentions of the old name in the doc comments of each family member
[[nodiscard]] auto doc_mentions(const mod::module_manager&               manager,
                                gsl::span<const sema::index::symbol_ref> family,
                                gsl::span<const located_span>            names,
                                std::string_view old_name) -> std::vector<located_span> {
    // Per module, the declarations whose docs count, and whether its `//!` does
    struct wanted {
        std::vector<source_location> starts;
        bool                         module_doc{false};
    };
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, wanted> by_module;
    const auto start_of{[](const mod::module_t& m, const sema::index::symbol& s) {
        return s.decl ? m.ast.location_of(*s.decl) : m.ast.location_of(s.name);
    }};
    for (const auto& member : family) {
        const auto& m{*member.owner};
        const auto& table{m.index.symbols()};
        const auto  declared{table.find(member.name)};
        if (!declared) { continue; }
        auto& into{by_module[&m]};
        into.starts.emplace_back(start_of(m, *declared));
        const auto holder{table.container(*declared)};
        into.module_doc = into.module_doc || !holder;
        for (const auto& other : table.all()) {
            if (!other.scope && other.container == declared->container) {
                into.starts.emplace_back(start_of(m, other));
            }
        }
    }
    for (const auto& at : names) {
        const auto m{manager.find_loaded(at.path)};
        const auto around{m ? m->index.symbols().enclosing(at.span.start) : stdx::none};
        if (around) { by_module[m.get()].starts.emplace_back(start_of(*m, *around)); }
    }

    std::vector<located_span> out;
    for (const auto& [m, want] : by_module) {
        ankerl::unordered_dense::set<usize> doc_lines;
        ankerl::unordered_dense::set<usize> module_lines;
        syntax::lexer                       lexer{std::string_view{m->source}};
        for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
             token = lexer.advance()) {
            if (token.type == syntax::token_type_t::DOC_COMMENT) { doc_lines.insert(token.line); }
            if (token.type == syntax::token_type_t::MODULE_DOC_COMMENT) {
                module_lines.insert(token.line);
            }
        }
        ankerl::unordered_dense::set<usize> lines;
        for (const auto start : want.starts) { doc_lines_at(doc_lines, start, lines); }
        if (want.module_doc) { lines.insert(module_lines.begin(), module_lines.end()); }
        backticked_in(*m, lines, old_name, out);
    }
    std::ranges::sort(
        out, {}, [](const located_span& at) { return std::tie(at.path, at.span.start); });
    const auto repeated{std::ranges::unique(out)};
    out.erase(repeated.begin(), repeated.end());
    return out;
}

// How many `@field(x, "name")` strings spell the old name without analysis tying them to a field
[[nodiscard]] auto unresolved_field_strings(const mod::module_manager& manager,
                                            std::string_view           old_name) -> usize {
    usize count{0};
    manager.each_module([&](const std::filesystem::path&, const mod::module_t& m) {
        for (const auto id : m.ast.nodes_of<ast::call_expr>()) {
            const auto& call{m.ast.get_as<ast::call_expr>(id)};
            if (ast::node_id{call.function}.get_builtin() != syntax::builtin_t::FIELD ||
                call.arguments.size() != 2) {
                continue;
            }
            const auto arg{call.arguments[1].as_opt<ast::expr_handle>()};
            const auto text{arg ? m.ast.get_as_opt<ast::string_expr>(ast::node_id{*arg})
                                : stdx::none};
            if (!text || text->value != old_name) { continue; }
            const auto at{m.ast.location_of(ast::node_id{*arg})};
            if (!m.index.at({at.line, at.column + 1})) { ++count; }
        }
    });
    return count;
}

} // namespace

namespace {

// The `.|name|` pattern field whose name is written at `at`, if one is
[[nodiscard]] auto shorthand_at(const mod::module_t& m, const located_span& at)
    -> stdx::option<shorthand_split> {
    if (m.path != at.path) { return stdx::none; }
    for (const auto id : m.ast.nodes_of<ast::initializer_expr>()) {
        for (const auto& entry : m.ast.get_as<ast::initializer_expr>(id).initializers) {
            if (!entry.shorthand || !entry.member) { continue; }
            const auto& access{m.ast.get_as<ast::implicit_access_expr>(*entry.member)};
            const auto  name{ast::node_id{access.member}};
            // The binding is at the name and the field at the `.` before it
            const bool binding{m.ast.location_of(name) == at.span.start};
            const bool field{m.ast.location_of(ast::node_id{*entry.member}) == at.span.start};
            if (!binding && !field) { continue; }
            return shorthand_split{
                .name          = at,
                .after_dot     = m.ast.location_of(entry.value),
                .field         = std::string{m.ast.get_as<ast::identifier_expr>(name).name},
                .renames_field = field,
            };
        }
    }
    return stdx::none;
}

} // namespace

auto rename_target_at(const mod::module_manager& manager,
                      const reference_index&     references,
                      const relation_index&      relations,
                      const mod::module_t&       module,
                      source_location            target,
                      const editable_file& may_edit) -> stdx::result<rename_target, std::string> {
    PROFILE_FUNCTION();
    const auto origin{name_at(module, target)};
    const auto definition{definition_location_at(manager, module, target)};
    const auto symbol{symbol_at(manager, module, target)};
    // `import std;` names a module without declaring a symbol
    if (!symbol) {
        const auto word{word_at(std::string_view{module.source}, target)};
        for (const auto id : module.ast.nodes_of<ast::import_stmt>()) {
            const auto& import_node{module.ast.get_as<ast::import_stmt>(id)};
            const auto  named{import_node.get_name(module.ast)};
            if (named && named->second == word && !import_node.alias) {
                return stdx::err{fmt::format(
                    "'{}' is named by what it imports; give the import an alias with `as` first",
                    word)};
            }
        }
    }
    if (!origin || !definition || !symbol) {
        return stdx::err{std::string{"There's no symbol to rename here"}};
    }

    if (manager.has_builtin_module() && manager.builtin_module().path == definition->path) {
        return stdx::err{std::string{"It's declared in the compiler's builtin module"}};
    }
    const auto owner{module_at(manager, definition->path)};
    const auto name{owner ? identifier_at(*owner, definition->span.start) : stdx::none};
    if (!owner || !name || role_of(*owner, *name) == name_role::UNKNOWN) {
        return stdx::err{std::string{"Renaming this symbol isn't supported"}};
    }

    const auto& spelled{owner->ast.get_as<ast::identifier_expr>(*name).name};

    // `import std;` takes its name from the library it imports
    for (const auto id : owner->ast.nodes_of<ast::import_stmt>()) {
        const auto& import_node{owner->ast.get_as<ast::import_stmt>(id)};
        const auto  named{import_node.get_name(owner->ast)};
        if (named && same_node(ast::node_id{named->first}, *name) && !import_node.alias) {
            return stdx::err{fmt::format(
                "'{}' is named by what it imports; give the import an alias with `as` first",
                spelled)};
        }
    }

    if (named_in_cfg(manager, spelled)) {
        return stdx::err{
            fmt::format("'{}' is named in an `@cfg` condition, whose uses the language "
                        "server doesn't find yet",
                        spelled)};
    }

    rename_target out{
        .name         = std::string{spelled},
        .origin       = origin->span,
        .definition   = *definition,
        .family       = family_of(manager, relations, *symbol),
        .names        = {},
        .doc_mentions = {},
    };
    ankerl::unordered_dense::set<located_span, located_span_hash> listed;
    const auto                                                    add{[&](const located_span& at) {
        if (listed.insert(at).second) { out.names.emplace_back(at); }
    }};
    for (const auto& member : out.family) {
        add(location_of(member));
        for (const auto& at : references.uses_of(member)) { add(at); }
    }
    // A `.|name|` the rename reaches splits once the field and binding names part ways
    for (const auto& at : out.names) {
        const auto m{module_at(manager, at.path)};
        if (auto split{m ? shorthand_at(*m, at) : stdx::none}) {
            out.shorthands.emplace_back(std::move(*split));
        }
    }
    out.doc_mentions             = doc_mentions(manager, out.family, out.names, out.name);
    out.unresolved_field_strings = unresolved_field_strings(manager, out.name);

    for (const auto& at : out.names) {
        if (may_edit(at.path)) { continue; }
        const bool declared{std::ranges::any_of(
            out.family, [&](const auto& member) { return location_of(member) == at; })};
        return stdx::err{fmt::format(
            "'{}' is {} outside the workspace", out.name, declared ? "declared" : "used")};
    }
    // A doc outside the workspace keeps its old wording
    std::erase_if(out.doc_mentions, [&](const located_span& at) { return !may_edit(at.path); });
    return out;
}

auto rename_edits(const rename_target& target, std::string_view new_name)
    -> std::vector<rename_edit> {
    std::vector<rename_edit> edits;
    for (const auto& name : target.names) {
        // `.|name|` splits into `.field = |binding|`, keeping whichever name isn't renamed
        const auto split{std::ranges::find(target.shorthands, name, &shorthand_split::name)};
        if (split != target.shorthands.end()) {
            edits.emplace_back<rename_edit>({
                .at   = {name.path, source_span{split->after_dot, split->after_dot}},
                .text = fmt::format("{} = ", split->renames_field ? new_name : split->field),
            });
            if (split->renames_field) { continue; }
        }
        edits.emplace_back<rename_edit>({.at = name, .text = std::string{new_name}});
    }
    for (const auto& mention : target.doc_mentions) {
        edits.emplace_back<rename_edit>({.at = mention, .text = std::string{new_name}});
    }
    return edits;
}

auto rename_conflict(const mod::module_manager& manager,
                     const relation_index&      relations,
                     const rename_target&       target,
                     std::string_view           new_name) -> stdx::option<std::string> {
    PROFILE_FUNCTION();
    if (new_name == target.name) { return stdx::none; }
    ankerl::unordered_dense::set<symbol_id, symbol_id_hash> renamed;
    for (const auto& member : target.family) { renamed.insert(id_of(member)); }
    const auto renaming{
        [&](const sema::index::symbol_ref& s) { return renamed.contains(id_of(s)); }};
    const auto where{[](const mod::module_t& m, source_location at) {
        return fmt::format("{}:{}:{}", m.path.filename().string(), at.line + 1, at.column + 1);
    }};

    // A name scopes resolve: not a member after a `.`, and not a declaration of the family
    member_names members;
    const auto   bare{[&](const mod::module_t& m, source_location at) {
        const auto name{m.index.at(at)};
        if (!name) { return false; }
        if (const auto type{name->written.as_opt<ast::explicit_type_id>()}) {
            return m.ast.get_as_opt<ast::identifier_expr>(*type).has_value();
        }
        const auto node{*name->node()};
        return m.ast.get_as_opt<ast::identifier_expr>(node) && !members.contains(m, node);
    }};
    const auto   declares{[&](const located_span& at) {
        return std::ranges::any_of(target.family,
                                   [&](const auto& member) { return location_of(member) == at; });
    }};

    // A name its container already has
    for (const auto& member : target.family) {
        for (const auto sibling : siblings_of(relations, member)) {
            const auto& home{*sibling.owner};
            if (!renaming(sibling) && spelling(home, sibling.name) == new_name) {
                return fmt::format("'{}' already names something at {}",
                                   new_name,
                                   where(home, home.ast.location_of(sibling.name)));
            }
        }
    }

    // A use another symbol of the new name would capture
    for (const auto& at : target.names) {
        const auto m{manager.find_loaded(at.path)};
        if (!m || declares(at) || !bare(*m, at.span.start)) { continue; }
        // Nearest first: the renamed symbol shadowing another of the new name is fine
        for (const auto visible : reachable_at(*m, at.span.start)) {
            if (renaming({.owner = m.get(), .name = visible->name})) { break; }
            if (spelling(*m, visible->name) == new_name) {
                return fmt::format("The use at {} would refer to the '{}' declared at {}",
                                   where(*m, at.span.start),
                                   new_name,
                                   where(*m, m->ast.location_of(visible->name)));
            }
        }
    }

    // A use of another symbol of the new name the renamed one would capture
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> scanned;
    for (const auto& member : target.family) {
        const auto& m{*member.owner};
        if (!scanned.insert(&m).second) { continue; }
        for (const auto& name : m.index.occurrences()) {
            if (spelling_of(m, name) != new_name || !bare(m, name.span.start)) { continue; }
            const auto now{name.symbol ? current_symbol(manager, *name.symbol) : stdx::none};
            if (now && renaming(*now)) { continue; }
            // Nearest first: the symbol the use names now shadowing the renamed one is fine
            bool captured{false};
            for (const auto visible : reachable_at(m, name.span.start)) {
                const sema::index::symbol_ref held{.owner = &m, .name = visible->name};
                if (now && id_of(held) == id_of(*now)) { break; }
                if (renaming(held)) {
                    captured = true;
                    break;
                }
            }
            if (captured) {
                return fmt::format("The use of '{}' at {} would refer to the renamed symbol",
                                   new_name,
                                   where(m, name.span.start));
            }
        }
    }
    return stdx::none;
}

auto invalid_new_name(std::string_view name) -> stdx::option<std::string> {
    if (name.empty()) { return std::string{"The new name is empty"}; }
    if (syntax::identifier_needs_raw(name)) {
        return fmt::format("'{}' isn't an identifier, or is a keyword", name);
    }
    return stdx::none;
}

} // namespace ghoti::lsp
