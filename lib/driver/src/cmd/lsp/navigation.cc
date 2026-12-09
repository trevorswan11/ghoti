#include "driver/cmd/lsp/navigation.hh"

#include <filesystem>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The start of a file, which a link to the whole file lands on
[[nodiscard]] auto file_start(const mod::module_t& file, source_span origin) -> navigation_target {
    const located_span start{file.path, {{0, 0}, {0, 0}}};
    return {.name = start, .whole = start, .origin = origin};
}

// The span of the node `id` in `m`
[[nodiscard]] auto span_of(const mod::module_t& m, ast::node_id id) -> source_span {
    return {m.ast.location_of(id), m.ast.end_location_of(id)};
}

// A symbol's name and, when it has one, the declaration that holds it
[[nodiscard]] auto symbol_target(const sema::index::symbol_ref& symbol, source_span origin)
    -> navigation_target {
    const auto& owner{*symbol.owner};
    const auto  name{location_of(symbol)};
    const auto  declared{owner.index.symbols().find(symbol.name)};
    const auto  whole{declared && declared->decl
                          ? located_span{owner.path, span_of(owner, *declared->decl)}
                          : name};
    return {.name = name, .whole = whole, .origin = origin};
}

// The import statement whose path string holds `target`
[[nodiscard]] auto import_path_at(const mod::module_t& module, source_location target)
    -> stdx::option<const ast::import_stmt&> {
    // An import inside an `@cfg` block isn't one of the roots
    for (const auto id : module.ast.nodes_of<ast::import_stmt>()) {
        const auto& import_node{module.ast.get_as<ast::import_stmt>(id)};
        if (!module.ast.get_as_opt<ast::string_expr>(import_node.payload)) { continue; }
        const auto span{span_of(module, ast::node_id{import_node.payload})};
        if (span.start <= target && target < span.end) { return import_node; }
    }
    return stdx::none;
}

// What a pointer, reference, slice or array holds, down to a type that holds nothing
[[nodiscard]] auto held_type(const sema::type& type) -> const sema::type& {
    constexpr usize                  MAX_DEPTH{16};
    gsl::not_null<const sema::type*> at{&type};
    for (usize i{0}; i < MAX_DEPTH; ++i) {
        const auto& data{at->get_data()};
        if (const auto ptr{data.as_opt<sema::types::pointer>()}) {
            at = &ptr->underlying;
        } else if (const auto ref{data.as_opt<sema::types::reference>()}) {
            at = &ref->underlying;
        } else if (const auto slice{data.as_opt<sema::types::slice>()}) {
            at = &slice->underlying;
        } else if (const auto arr{data.as_opt<sema::types::array>()}) {
            at = &arr->underlying;
        } else {
            break;
        }
    }
    return *at;
}

// The module and expression that declare a struct, union or enum type
struct declaring_node {
    gsl::not_null<const mod::module_t*> owner;
    ast::node_id                        node;
};

[[nodiscard]] auto declaring_node_of(const sema::type& type) -> stdx::option<declaring_node> {
    const auto& data{type.get_data()};
    const auto  from{[](const auto& nominal) -> stdx::option<declaring_node> {
        if (!nominal.node) { return stdx::none; }
        return declaring_node{.owner = &nominal.enclosing, .node = *nominal.node};
    }};
    if (const auto st{data.as_opt<sema::types::struct_t>()}) { return from(*st); }
    if (const auto un{data.as_opt<sema::types::union_t>()}) { return from(*un); }
    if (const auto en{data.as_opt<sema::types::enum_t>()}) { return from(*en); }
    return stdx::none;
}

} // namespace

auto definition_target_at(const mod::module_manager& manager,
                          const mod::module_t&       module,
                          source_location            target) -> stdx::option<navigation_target> {
    PROFILE_FUNCTION();
    if (const auto import_node{import_path_at(module, target)}) {
        const auto file{imported_module(manager, module, *import_node)};
        if (!file) { return stdx::none; }
        return file_start(*file, span_of(module, ast::node_id{import_node->payload}));
    }

    const auto found{name_at(module, target)};
    if (!found) { return stdx::none; }

    // An import alias leads to the file it imports, as an `#include` does
    if (const auto type{type_of(module, *found)}) {
        if (const auto imported{type->get_data().as_opt<sema::types::module_t>()}) {
            return file_start(imported->imported, found->span);
        }
    }

    if (!found->symbol) {
        const located_span self{module.path, found->span};
        return navigation_target{.name = self, .whole = self, .origin = found->span};
    }
    const auto symbol{current_symbol(manager, *found->symbol)};
    if (!symbol) { return stdx::none; }
    return symbol_target(*symbol, found->span);
}

auto type_definition_at(const mod::module_manager& manager,
                        const mod::module_t&       module,
                        source_location            target) -> stdx::option<navigation_target> {
    PROFILE_FUNCTION();
    const auto found{name_at(module, target)};
    auto       type{found ? type_of(module, *found) : stdx::none};
    auto       origin{found ? stdx::option<source_span>{found->span} : stdx::none};
    if (!type) {
        const auto node{expression_at(module, target)};
        type = node ? module.get_sema_type_opt(*node) : stdx::none;
        if (node) { origin = span_of(module, *node); }
    }
    if (!type || !origin) { return stdx::none; }

    const auto declared{declaring_node_of(held_type(*type))};
    if (!declared) { return stdx::none; }
    const auto& owner{*declared->owner};

    // The type's own declaration is the symbol whose declaration holds its expression most closely
    const auto holder{owner.index.symbols().enclosing(owner.ast.location_of(declared->node))};
    if (holder) {
        const sema::index::symbol_ref symbol{.owner = &owner, .name = holder->name};
        if (const auto current{current_symbol(manager, symbol)}) {
            return symbol_target(*current, *origin);
        }
    }
    const located_span whole{owner.path, span_of(owner, declared->node)};
    return navigation_target{.name = whole, .whole = whole, .origin = *origin};
}

auto import_links(const mod::module_manager& manager, const mod::module_t& module)
    -> std::vector<import_link> {
    std::vector<import_link> links;
    for (const auto id : module.ast.nodes_of<ast::import_stmt>()) {
        const auto& import_node{module.ast.get_as<ast::import_stmt>(id)};
        if (!module.ast.get_as_opt<ast::string_expr>(import_node.payload)) { continue; }
        if (const auto file{imported_module(manager, module, import_node)}) {
            links.emplace_back<import_link>(
                {.at = span_of(module, ast::node_id{import_node.payload}), .target = file->path});
        }
    }
    return links;
}

} // namespace ghoti::lsp
