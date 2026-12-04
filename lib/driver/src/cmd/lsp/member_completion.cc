#include "driver/cmd/lsp/member_completion.hh"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/ast/type.hh"
#include "compiler/module/module.hh"
#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/completion.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

namespace {

// Paths that alias each other can't send resolution around forever
constexpr usize MAX_ALIAS_DEPTH{16};

// What finishes a half-typed `x.` so the function around it parses
constexpr std::string_view PLACEHOLDER{"__ghoti_completion"};
constexpr std::string_view PLACEHOLDER_STMT{"__ghoti_completion;"};

[[nodiscard]] auto is_word_char(char c) -> bool {
    return std::isalnum(static_cast<u8>(c)) != 0 || c == '_';
}

// Byte offset of a zero-based line and column, clamped to the end of the text
[[nodiscard]] auto offset_of(std::string_view source, source_location target) -> usize {
    usize offset{0};
    for (usize line{0}; line < target.line && offset < source.size(); ++line) {
        const auto newline{source.find('\n', offset)};
        if (newline == std::string_view::npos) { return source.size(); }
        offset = newline + 1;
    }
    return std::min(offset + target.column, source.size());
}

// The identifier before the `.` the cursor follows, skipping the word being typed after it
[[nodiscard]] auto receiver_at(std::string_view source, source_location target)
    -> stdx::option<std::string_view> {
    auto at{offset_of(source, target)};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == 0 || source[at - 1] != '.') { return stdx::none; }
    const auto end{--at};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == end) { return stdx::none; }
    return source.substr(at, end - at);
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

// `a.b.c` as its names, none for any other expression
[[nodiscard]] auto path_of(const ast::AST& tree, ast::node_id expr)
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

// A written type's names when it's a plain path like `T` or `std.cmp.Comparable`
[[nodiscard]] auto type_path_of(const ast::AST& tree, ast::explicit_type_id type)
    -> stdx::option<std::vector<std::string_view>> {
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

// An interface declaration with the module that holds it
struct found_interface {
    gsl::not_null<const mod::module_t*>       owner;
    gsl::not_null<const ast::interface_expr*> iface;
};

// The module `import` brings in, if it's loaded
[[nodiscard]] auto imported_module(const mod::module_manager& manager,
                                   const mod::module_t&       from,
                                   const ast::import_stmt&    import_node)
    -> stdx::option<const mod::module_t&> {
    if (const auto file{from.ast.get_as_opt<ast::string_expr>(import_node.payload)}) {
        return manager.find_loaded((from.parent_path / file->value).lexically_normal());
    }
    const auto library{from.ast.get_as_opt<ast::identifier_expr>(import_node.payload)};
    if (!library) { return stdx::none; }
    return manager.find_loaded_library_module(library->name);
}

// Follows `path` from `from`'s top level through imports and aliases to an interface
[[nodiscard]] auto resolve_interface(const mod::module_manager&        manager,
                                     const mod::module_t&              from,
                                     gsl::span<const std::string_view> path,
                                     usize depth) -> stdx::option<found_interface> {
    if (path.empty() || depth > MAX_ALIAS_DEPTH) { return stdx::none; }
    const auto head{path.front()};
    const auto rest{path.subspan(1)};
    if (head == "builtin" && manager.has_builtin_module() && &manager.builtin_module() != &from) {
        return resolve_interface(manager, manager.builtin_module(), rest, depth + 1);
    }

    for (const auto root : from.ast.get_roots()) {
        if (const auto import_node{from.ast.get_as_opt<ast::import_stmt>(root)}) {
            const auto named{import_node->get_name(from.ast)};
            if (!named || named->second != head) { continue; }
            const auto target{imported_module(manager, from, *import_node)};
            if (!target) { return stdx::none; }
            return resolve_interface(manager, *target, rest, depth + 1);
        }

        const auto decl{from.ast.get_as_opt<ast::decl_stmt>(root)};
        if (!decl || !decl->value) { continue; }
        const auto name{from.ast.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name || name->name != head) { continue; }

        if (rest.empty()) {
            if (const auto iface{from.ast.get_as_opt<ast::interface_expr>(*decl->value)}) {
                return found_interface{.owner = &from, .iface = iface.get()};
            }
        }

        // An alias like `pub const Comparable = builtin.Comparable;` goes on from what it names
        auto aliased{path_of(from.ast, *decl->value)};
        if (!aliased) { return stdx::none; }
        aliased->insert(aliased->end(), rest.begin(), rest.end());
        return resolve_interface(manager, from, *aliased, depth + 1);
    }
    return stdx::none;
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
                     nlohmann::json&            out,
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
        if (const auto next{resolve_interface(manager, owner, *path, 0)}) {
            collect_members(manager, *next, seen, out, depth + 1);
        }
    }
}

// The completions `receiver`'s bounds in `fn` offer, null when it has none
auto members_from(const mod::module_manager& manager,
                  const mod::module_t&       module,
                  const ast::function_expr&  fn,
                  std::string_view           receiver) -> nlohmann::json {
    const auto bounds{bounds_of(module.ast, fn, receiver)};
    if (bounds.empty()) { return nullptr; }

    auto                     out = nlohmann::json::array();
    std::vector<std::string> seen;
    for (const auto bound : bounds) {
        const auto path{type_path_of(module.ast, bound)};
        if (!path) { continue; }
        if (const auto found{resolve_interface(manager, module, *path, 0)}) {
            collect_members(manager, *found, seen, out, 0);
        }
    }
    return out;
}

} // namespace

auto bound_member_completions(const mod::module_manager& manager,
                              const mod::module_t&       module,
                              source_location            target) -> nlohmann::json {
    const std::string_view source{module.source};
    const auto             receiver{receiver_at(source, target)};
    if (!receiver) { return nullptr; }
    if (const auto fn{enclosing_function(module, target)}) {
        return members_from(manager, module, *fn, *receiver);
    }

    // A half-typed `x.` drops the function from the parse, so parse it again finished with a
    // placeholder member, then with a `;` after that too
    const auto cursor{offset_of(source, target)};
    for (const auto patch : {std::string_view{PLACEHOLDER}, std::string_view{PLACEHOLDER_STMT}}) {
        std::string text{source.substr(0, cursor)};
        text += patch;
        text += source.substr(cursor);

        mod::module_t patched{module.path, module.parent_path, source_file{std::move(text)}};
        ghoti::arena  arena;
        DISCARD(mod::parse_source(patched.source, patched.ast, arena));
        if (const auto fn{enclosing_function(patched, target)}) {
            return members_from(manager, patched, *fn, *receiver);
        }
    }
    return nullptr;
}

} // namespace ghoti::lsp
