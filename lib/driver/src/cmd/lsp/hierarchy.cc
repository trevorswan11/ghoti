#include "driver/cmd/lsp/hierarchy.hh"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

using sema::index::symbol_ref;

[[nodiscard]] auto span_of(const mod::module_t& m, ast::node_id node) -> located_span {
    return {.path = m.path, .span = {m.ast.location_of(node), m.ast.end_location_of(node)}};
}

// An entry for `symbol` declared by `found`, of `kind`, with `detail`
[[nodiscard]] auto entry_of(const symbol_ref&        symbol,
                            const found_declaration& found,
                            symbol_kind              kind,
                            std::string              detail) -> hierarchy_entry {
    const auto& owner{*found.owner};
    const auto  declared{owner.index.symbols().find(symbol.name)};
    return {
        .symbol = symbol,
        .name   = std::string{owner.ast.get_as<ast::identifier_expr>(symbol.name).name},
        .kind   = kind,
        .detail = std::move(detail),
        .whole = declared && declared->decl ? span_of(owner, *declared->decl) : location_of(symbol),
        .named = location_of(symbol),
    };
}

// The interface a written type names, like `Shape` or `std.cmp.Comparable`
[[nodiscard]] auto named_type(const mod::module_manager& manager,
                              const mod::module_t&       m,
                              ast::explicit_type_id      type) -> stdx::option<symbol_ref> {
    const auto use{m.index.of(type, m)};
    if (!use || !use->symbol) { return stdx::none; }
    return current_symbol(manager, *use->symbol);
}

// The interface a symbol declares
[[nodiscard]] auto interface_of(const symbol_ref& symbol)
    -> stdx::option<const ast::interface_expr&> {
    const auto found{statement_of(symbol)};
    if (!found || !found->decl->value) { return stdx::none; }
    return found->owner->ast.get_as_opt<ast::interface_expr>(*found->decl->value);
}

// Groups calls by the symbol each one names, in the order each symbol is first met
class call_groups {
  public:
    auto add(const symbol_ref& symbol, const located_span& at) -> void {
        const auto [slot, fresh]{index_.try_emplace(id_of(symbol), groups_.size())};
        if (fresh) {
            const auto entry{call_entry(symbol)};
            if (!entry) {
                index_.erase(id_of(symbol));
                return;
            }
            groups_.emplace_back<hierarchy_call>({.entry = *entry, .at = {}});
        }
        groups_[slot->second].at.emplace_back(at);
    }

    [[nodiscard]] auto take() -> std::vector<hierarchy_call> { return std::move(groups_); }

  private:
    ankerl::unordered_dense::map<symbol_id, usize, symbol_id_hash> index_;
    std::vector<hierarchy_call>                                    groups_;
};

} // namespace

auto call_entry(const symbol_ref& symbol) -> stdx::option<hierarchy_entry> {
    const auto found{statement_of(symbol)};
    const auto fn{found && found->decl->value
                      ? found->owner->ast.get_as_opt<ast::function_expr>(*found->decl->value)
                      : stdx::none};
    if (!fn) { return stdx::none; }
    const auto& owner{*found->owner};
    auto        header{collapse_whitespace(
        owner.source_between(owner.ast.location_of(*found->decl->value),
                             owner.ast.end_location_of(fn->explicit_return_type)))};
    return entry_of(
        symbol, *found, fn->self ? symbol_kind::METHOD : symbol_kind::FUNCTION, std::move(header));
}

auto incoming_calls(const mod::module_manager& manager,
                    const reference_index&     references,
                    const symbol_ref&          symbol) -> std::vector<hierarchy_call> {
    PROFILE_FUNCTION();
    call_groups groups;
    for (const auto& call : callers_of(manager, references, symbol)) {
        if (call.caller) { groups.add(*call.caller, call.at); }
    }
    return groups.take();
}

auto outgoing_calls(const mod::module_manager& manager, const symbol_ref& symbol)
    -> std::vector<hierarchy_call> {
    PROFILE_FUNCTION();
    const auto& m{*symbol.owner};
    const auto  declared{m.index.symbols().find(symbol.name)};
    if (!declared || !declared->decl) { return {}; }
    const auto body{span_of(m, *declared->decl).span};

    // The calls written inside the declaration, nested functions' included
    const use_kinds kinds{m};
    call_groups     groups;
    for (const auto& name : m.index.occurrences()) {
        if (name.span.start < body.start || body.end <= name.span.start || !name.symbol) {
            continue;
        }
        if (kinds.of(name) != use_kind::CALL) { continue; }
        if (const auto callee{current_symbol(manager, *name.symbol)}) {
            groups.add(*callee, {.path = m.path, .span = name.span});
        }
    }
    return groups.take();
}

auto type_entry(const symbol_ref& symbol) -> stdx::option<hierarchy_entry> {
    const auto found{statement_of(symbol)};
    if (!found || !found->decl->value) { return stdx::none; }
    const auto& tree{found->owner->ast};
    const auto  value{*found->decl->value};
    const auto  kind{[&]() -> stdx::option<symbol_kind> {
        if (tree.get_as_opt<ast::interface_expr>(value)) { return symbol_kind::INTERFACE; }
        if (tree.get_as_opt<ast::enum_expr>(value)) { return symbol_kind::ENUM; }
        if (tree.get_as_opt<ast::struct_expr>(value)) { return symbol_kind::STRUCT; }
        if (tree.get_as_opt<ast::union_expr>(value)) { return symbol_kind::STRUCT; }
        return stdx::none;
    }()};
    if (!kind) { return stdx::none; }

    // `struct`, `union(enum)` or `interface : A + B`, as written before the brace
    const auto source{found->owner->source_of(value)};
    auto       head{collapse_whitespace(source.substr(0, source.find('{')))};
    head.erase(head.find_last_not_of(' ') + 1);
    return entry_of(symbol, *found, *kind, std::move(head));
}

auto supertypes(const mod::module_manager& manager,
                const relation_index&      relations,
                const symbol_ref&          symbol) -> std::vector<hierarchy_entry> {
    PROFILE_FUNCTION();
    std::vector<hierarchy_entry>                            out;
    ankerl::unordered_dense::set<symbol_id, symbol_id_hash> listed;
    const auto                                              add{[&](const symbol_ref& of) {
        if (!listed.insert(id_of(of)).second) { return; }
        if (auto entry{type_entry(of)}) { out.emplace_back(std::move(*entry)); }
    }};

    // An interface's requirements, `interface : A + B`
    if (const auto iface{interface_of(symbol)}) {
        for (const auto required : iface->requirements) {
            if (const auto named{named_type(manager, *symbol.owner, required)}) { add(*named); }
        }
        return out;
    }

    // A type's interfaces, from its `impl` blocks
    for (const auto& block : relations.impls_for(symbol)) {
        if (block.interface) { add(*block.interface); }
    }
    return out;
}

auto subtypes(const mod::module_manager& manager,
              const relation_index&      relations,
              const symbol_ref&          symbol) -> std::vector<hierarchy_entry> {
    PROFILE_FUNCTION();
    std::vector<hierarchy_entry>                            out;
    ankerl::unordered_dense::set<symbol_id, symbol_id_hash> listed;
    const auto                                              add{[&](const symbol_ref& of) {
        if (!listed.insert(id_of(of)).second) { return; }
        if (auto entry{type_entry(of)}) { out.emplace_back(std::move(*entry)); }
    }};
    if (!interface_of(symbol)) { return out; }

    // The types its `impl` blocks are written for
    for (const auto& block : relations.impls_of(symbol)) {
        if (block.target) { add(*block.target); }
    }

    // The interfaces naming it as a requirement
    const auto wanted{id_of(symbol)};
    manager.each_module([&](const std::filesystem::path&, const mod::module_t& m) {
        for (const auto& declared : m.index.symbols().all()) {
            const symbol_ref candidate{.owner = &m, .name = declared.name};
            const auto       iface{declared.decl ? interface_of(candidate) : stdx::none};
            if (!iface) { continue; }
            for (const auto required : iface->requirements) {
                const auto named{named_type(manager, m, required)};
                if (named && id_of(*named) == wanted) { add(candidate); }
            }
        }
    });
    return out;
}

} // namespace ghoti::lsp
