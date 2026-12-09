#include "driver/cmd/lsp/member_completion.hh"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/declaration.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

namespace {

// Paths that alias each other can't send resolution around forever
constexpr usize MAX_ALIAS_DEPTH{16};

// The identifier before the `.` the cursor follows, skipping the word being typed after it
[[nodiscard]] auto receiver_at(std::string_view source, source_location target)
    -> stdx::option<std::string_view> {
    auto at{offset_of(source, target)};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == 0 || source[at - 1] != '.') { return stdx::none; }
    const auto end{--at};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == end) { return stdx::none; }
    return stdx::string::substr(source, at, end - at);
}

[[nodiscard]] auto contains(const ast::AST& tree, ast::node_id id, source_location point) -> bool {
    const auto start{tree.location_of(id)};
    const auto end{tree.end_location_of(id)};
    const auto before{[](source_location a, source_location b) {
        return a.line < b.line || (a.line == b.line && a.column <= b.column);
    }};
    return before(start, point) && before(point, end);
}

// The top-level function whose declaration holds `target`
[[nodiscard]] auto enclosing_function(const mod::module_t& module, source_location target)
    -> stdx::option<const ast::function_expr&> {
    for (const auto root : module.ast.get_roots()) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root)};
        if (!decl || !decl->value || !contains(module.ast, root, target)) { continue; }
        return module.ast.get_as_opt<ast::function_expr>(*decl->value);
    }
    return stdx::none;
}

// An interface declaration with the module that holds it
struct found_interface {
    gsl::not_null<const mod::module_t*>       owner;
    gsl::not_null<const ast::interface_expr*> iface;
};

[[nodiscard]] auto resolve_interface(const mod::module_manager&        manager,
                                     const mod::module_t&              from,
                                     gsl::span<const std::string_view> path)
    -> stdx::option<found_interface> {
    const auto found{resolve_declaration(manager, from, path)};
    if (!found) { return stdx::none; }
    const auto iface{found->owner->ast.get_as_opt<ast::interface_expr>(*found->decl->value)};
    if (!iface) { return stdx::none; }
    return found_interface{.owner = found->owner, .iface = iface.get()};
}

// What the receiver's bounds name: its `impl I` interfaces, or the `where` items on its type
[[nodiscard]] auto bounds_of(const ast::AST&           tree,
                             const ast::function_expr& fn,
                             std::string_view receiver) -> std::vector<ast::explicit_type_id> {
    for (usize i{0}; i < fn.parameters.size(); ++i) {
        const auto& param{fn.parameters[i]};
        const auto  name{tree.get_as_opt<ast::identifier_expr>(param.name)};
        if (!name || name->name != receiver || !param.explicit_type) { continue; }

        for (const auto& bound : fn.impl_bounds) {
            if (bound.param_index == i) { return bound.interfaces; }
        }

        const auto type_path{type_path_of(tree, *param.explicit_type)};
        if (!type_path || type_path->size() != 1) { return {}; }
        std::vector<ast::explicit_type_id> bounds;
        for (const auto& item : fn.where_clause) {
            if (!item.subject) { continue; }
            const auto subject{type_path_of(tree, *item.subject)};
            if (subject && *subject == *type_path) {
                bounds.insert(bounds.end(), item.interfaces.begin(), item.interfaces.end());
            }
        }
        return bounds;
    }
    return {};
}

// The members of `found` and of every interface it requires, once each by name
auto collect_members(const mod::module_manager& manager,
                     const found_interface&     found,
                     std::vector<std::string>&  seen,
                     json&                      out,
                     usize                      depth) -> void {
    if (depth > MAX_ALIAS_DEPTH) { return; }
    const auto& owner{*found.owner};
    const auto  add{[&](std::string_view name, completion_kind kind, std::string detail) {
        if (std::ranges::contains(seen, name)) { return; }
        seen.emplace_back(name);
        out.push_back({
            {"label", std::string{name}},
            {"kind", std::to_underlying(kind)},
            {"detail", std::move(detail)},
        });
    }};

    for (const auto& method : found.iface->methods) {
        const auto name{owner.ast.get_as_opt<ast::identifier_expr>(method.name)};
        const auto fn{owner.ast.get_as_opt<ast::function_expr>(method.signature)};
        if (!name || !fn) { continue; }
        add(name->name,
            completion_kind::METHOD,
            std::string{owner.source_between(owner.ast.location_of(method.signature),
                                             owner.ast.end_location_of(fn->explicit_return_type))});
    }
    for (const auto& constant : found.iface->assoc_consts) {
        const auto name{owner.ast.get_as_opt<ast::identifier_expr>(constant.name)};
        if (!name) { continue; }
        add(name->name,
            completion_kind::CONSTANT,
            std::string{owner.source_of(constant.explicit_type)});
    }

    for (const auto required : found.iface->requirements) {
        const auto path{type_path_of(owner.ast, required)};
        if (!path) { continue; }
        if (const auto next{resolve_interface(manager, owner, *path)}) {
            collect_members(manager, *next, seen, out, depth + 1);
        }
    }
}

// The completions `receiver`'s bounds in `fn` offer, null when it has none
auto members_from(const mod::module_manager& manager,
                  const mod::module_t&       module,
                  const ast::function_expr&  fn,
                  std::string_view           receiver) -> json {
    const auto bounds{bounds_of(module.ast, fn, receiver)};
    if (bounds.empty()) { return nullptr; }

    auto                     out = json::array();
    std::vector<std::string> seen;
    for (const auto bound : bounds) {
        const auto path{type_path_of(module.ast, bound)};
        if (!path) { continue; }
        if (const auto found{resolve_interface(manager, module, *path)}) {
            collect_members(manager, *found, seen, out, 0);
        }
    }
    return out;
}

// The members a value of one type has, once each by name
class member_list {
  public:
    member_list(const mod::module_manager& manager,
                const sema::type_name_map& type_names,
                const mod::module_t&       from)
        : manager_{manager}, type_names_{type_names}, from_{from} {}

    [[nodiscard]] auto take() -> json { return std::move(out_); }

    auto add(std::string_view name, completion_kind kind, std::string detail) -> void {
        if (std::ranges::contains(seen_, name)) { return; }
        seen_.emplace_back(name);
        out_.push_back({
            {"label", std::string{name}},
            {"kind", std::to_underlying(kind)},
            {"detail", std::move(detail)},
        });
    }

    auto add_field(std::string_view name, stdx::option<sema::type&> type) -> void {
        add(name, completion_kind::FIELD, type ? type->to_string(type_names_) : std::string{});
    }

    // The methods among `members`, which a value reaches only when they take `self`
    auto add_methods(const mod::module_t& owner, const ast::member_list& members) -> void {
        for (const auto member : members) {
            const auto decl{owner.ast.get_as_opt<ast::decl_stmt>(member)};
            if (!decl || !decl->value) { continue; }
            const auto name{owner.ast.get_as_opt<ast::identifier_expr>(decl->name)};
            const auto fn{owner.ast.get_as_opt<ast::function_expr>(*decl->value)};
            if (!name || !fn || !fn->self) { continue; }
            if (&owner != &from_ && !decl->has_modifier(ast::decl_modifiers::PUBLIC)) { continue; }
            add(name->name,
                completion_kind::METHOD,
                std::string{
                    owner.source_between(owner.ast.location_of(*decl->value),
                                         owner.ast.end_location_of(fn->explicit_return_type))});
        }
    }

    // The methods of each `impl` block written for the type `node` declares in `owner`
    auto add_impls(const relation_index& relations, const mod::module_t& owner, ast::node_id node)
        -> void {
        const auto& symbols{owner.index.symbols()};
        const auto  declares{[&](const sema::index::symbol& s) {
            const auto decl{s.decl ? owner.ast.get_as_opt<ast::decl_stmt>(*s.decl) : stdx::none};
            return decl && decl->value && decl->value->get_index() == node.get_index();
        }};
        const auto  all{symbols.all()};
        const auto  symbol{std::ranges::find_if(all, declares)};
        if (symbol == all.end()) { return; }

        const auto impls{relations.impls_for({.owner = &owner, .name = symbol->name})};
        for (const auto& impl : impls) {
            add_methods(*impl.owner, impl.owner->ast.get_as<ast::impl_stmt>(impl.block).members);
        }
        // What a block leaves to its interface's defaults is still a method of the type
        for (const auto& impl : impls) {
            const auto declared{impl.interface.and_then(sema::declaration_of)};
            if (!declared || !declared->owner || !declared->decl) { continue; }
            const auto& home{*declared->owner};
            const auto  decl{home.ast.get_as_opt<ast::decl_stmt>(*declared->decl)};
            const auto  iface{decl && decl->value
                                  ? home.ast.get_as_opt<ast::interface_expr>(*decl->value)
                                  : stdx::none};
            if (!iface) { continue; }
            collect_members(manager_, {.owner = &home, .iface = iface.get()}, seen_, out_, 0);
        }
    }

  private:
    const mod::module_manager& manager_;
    const sema::type_name_map& type_names_;
    const mod::module_t&       from_;
    std::vector<std::string>   seen_{};
    json                       out_ = json::array();
};

// A value's type with the references and pointers a member access reads through taken off
[[nodiscard]] auto read_through(const sema::type& type) -> const sema::type& {
    gsl::not_null<const sema::type*> at{&type};
    for (;;) {
        if (const auto ref{at->get_data().as_opt<sema::types::reference>()}) {
            at = &ref->underlying;
        } else if (const auto ptr{at->get_data().as_opt<sema::types::pointer>()}) {
            at = &ptr->underlying;
        } else {
            return *at;
        }
    }
}

} // namespace

auto receiver_member_completions(const mod::module_manager& manager,
                                 const relation_index&      relations,
                                 const sema::type_name_map& type_names,
                                 const mod::module_t&       module,
                                 const completion_context&  context) -> json {
    PROFILE_FUNCTION();
    if (!context.receiver_end) { return nullptr; }
    const auto receiver{expression_at(module, *context.receiver_end)};
    const auto typed{receiver ? module.get_sema_type_opt(*receiver) : stdx::none};
    if (!typed) { return nullptr; }

    const auto& type{read_through(*typed)};
    const auto& data{type.get_data()};
    member_list members{manager, type_names, module};
    if (const auto st{data.as_opt<sema::types::struct_t>()}) {
        const bool foreign{&st->enclosing != &module};
        for (usize i{0}; i < st->field_names.size(); ++i) {
            if (foreign && !st->is_field_public(i)) { continue; }
            members.add_field(st->field_names[i], st->fields[i]);
        }
        if (st->node) {
            const auto& expr{st->enclosing.ast.get_as<ast::struct_expr>(*st->node)};
            members.add_methods(st->enclosing, expr.members);
            members.add_impls(relations, st->enclosing, *st->node);
        }
    } else if (const auto un{data.as_opt<sema::types::union_t>()}) {
        for (usize i{0}; i < un->field_names.size(); ++i) {
            members.add_field(un->field_names[i], un->fields[i]);
        }
        if (un->node) {
            const auto& expr{un->enclosing.ast.get_as<ast::union_expr>(*un->node)};
            members.add_methods(un->enclosing, expr.members);
            members.add_impls(relations, un->enclosing, *un->node);
        }
    } else if (const auto en{data.as_opt<sema::types::enum_t>()}) {
        if (!en->node) { return nullptr; }
        const auto& expr{en->enclosing.ast.get_as<ast::enum_expr>(*en->node)};
        members.add_methods(en->enclosing, expr.members);
        members.add_impls(relations, en->enclosing, *en->node);
    } else if (const auto slice{data.as_opt<sema::types::slice>()}) {
        members.add("len", completion_kind::FIELD, "usize");
        members.add("ptr",
                    completion_kind::FIELD,
                    fmt::format("^{}", slice->underlying.to_string(type_names)));
    } else if (const auto array{data.as_opt<sema::types::array>()}) {
        members.add("len", completion_kind::FIELD, "usize");
        members.add("ptr",
                    completion_kind::FIELD,
                    fmt::format("^{}", array->underlying.to_string(type_names)));
    } else {
        return nullptr;
    }

    return members.take();
}

auto bound_member_completions(const mod::module_manager& manager,
                              const mod::module_t&       module,
                              source_location            target) -> json {
    PROFILE_FUNCTION();
    const std::string_view source{module.source};
    const auto             receiver{receiver_at(source, target)};
    if (!receiver) { return nullptr; }
    // A half-typed `x.` keeps its function in a recovered tree
    if (const auto fn{enclosing_function(module, target)}) {
        return members_from(manager, module, *fn, *receiver);
    }
    return nullptr;
}

} // namespace ghoti::lsp
