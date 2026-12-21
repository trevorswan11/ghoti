#include "driver/cmd/lsp/references.hh"

#include <algorithm>
#include <filesystem>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

using sema::index::symbol_ref;

// The symbol in `now`, the module that replaced the one `symbol` was declared in
[[nodiscard]] auto found_again(const mod::module_manager& manager,
                               const symbol_ref&          symbol,
                               const mod::module_t&       now) -> stdx::option<symbol_ref> {
    const auto& was{*symbol.owner};
    if (const auto declared{was.index.symbols().find(symbol.name)}) {
        const auto same{now.index.symbols().find(declared->key)};
        return same.transform(
            [&](const auto& s) { return symbol_ref{.owner = &now, .name = s.name}; });
    }

    // A name the symbol table doesn't hold is followed through the edit by its position
    const located_span before{was.path, {was.ast.location_of(symbol.name), {}}};
    const auto         moved{now.index.at(manager.current(was, before).span.start)};
    const auto         node{moved ? moved->node() : stdx::none};
    return node.transform(
        [&](ast::node_id name) { return symbol_ref{.owner = &now, .name = name}; });
}

} // namespace

auto current_symbol(const mod::module_manager& manager, const symbol_ref& symbol)
    -> stdx::option<symbol_ref> {
    const auto now{manager.find_loaded(symbol.owner->path)};
    if (!now || now.get() == symbol.owner.get()) { return symbol; }
    return found_again(manager, symbol, *now);
}

auto symbol_at(const mod::module_manager& manager,
               const mod::module_t&       module,
               source_location            target) -> stdx::option<symbol_ref> {
    const auto found{name_at(module, target)};
    if (!found || !found->symbol) { return stdx::none; }
    return current_symbol(manager, *found->symbol);
}

auto location_of(const symbol_ref& symbol) -> located_span {
    const auto& tree{symbol.owner->ast};
    return {symbol.owner->path, {tree.location_of(symbol.name), tree.end_location_of(symbol.name)}};
}

auto definition_location_at(const mod::module_t& module, source_location target)
    -> stdx::option<located_span> {
    PROFILE_FUNCTION();
    const auto found{name_at(module, target)};
    if (!found) { return stdx::none; }
    if (found->symbol) { return location_of(*found->symbol); }
    return located_span{module.path, found->span};
}

auto definition_location_at(const mod::module_manager& manager,
                            const mod::module_t&       module,
                            source_location            target) -> stdx::option<located_span> {
    PROFILE_FUNCTION();
    const auto found{name_at(module, target)};
    if (!found) { return stdx::none; }
    if (!found->symbol) { return located_span{module.path, found->span}; }
    return current_symbol(manager, *found->symbol).transform(location_of);
}

auto id_of(const symbol_ref& symbol) -> symbol_id {
    const auto& owner{*symbol.owner};
    return {owner.path, owner.index.symbols().key_of(owner, symbol.name)};
}

reference_index::reference_index(const mod::module_manager& manager) {
    PROFILE_FUNCTION();
    // Which module holds each one's path now, looked up once per module
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>,
                                 stdx::option<const mod::module_t&>>
               current;
    const auto now_of{[&](gsl::not_null<const mod::module_t*> owner) {
        const auto [slot, fresh]{current.try_emplace(owner)};
        if (fresh) { slot->second = manager.find_loaded(owner->path); }
        return slot->second;
    }};

    manager.each_module([&](const std::filesystem::path& path, const mod::module_t& mod) {
        for (const auto& name : mod.index.occurrences()) {
            if (!name.symbol) { continue; }
            const auto now{now_of(name.symbol->owner)};
            const auto symbol{!now || now.get() == name.symbol->owner.get()
                                  ? stdx::option<symbol_ref>{*name.symbol}
                                  : found_again(manager, *name.symbol, *now)};
            if (!symbol) { continue; }

            // A declared name stands for itself, and isn't a use
            const located_span here{.path = path, .span = name.span};
            if (symbol->owner.get() == &mod && location_of(*symbol).span == name.span) { continue; }
            uses_[id_of(*symbol)].emplace_back(here);
        }
    });

    // A module's names are in source order, so a repeat sits beside what it repeats
    for (auto& [symbol, uses] : uses_) {
        const auto repeated{std::ranges::unique(uses)};
        uses.erase(repeated.begin(), repeated.end());
    }
}

auto reference_index::uses_of(const symbol_ref& symbol) const -> gsl::span<const located_span> {
    const auto found{uses_.find(id_of(symbol))};
    if (found == uses_.end()) { return {}; }
    return found->second;
}

auto find_references(const mod::module_manager& manager, const symbol_ref& symbol)
    -> std::vector<located_span> {
    const reference_index index{manager};
    const auto            uses{index.uses_of(symbol)};
    return {uses.begin(), uses.end()};
}

auto reference_index::uses_of(const mod::module_manager& manager,
                              const located_span&        definition) const
    -> gsl::span<const located_span> {
    const auto owner{manager.find_loaded(definition.path)};
    const auto symbol{owner ? symbol_at(manager, *owner, definition.span.start) : stdx::none};
    if (!symbol) { return {}; }
    return uses_of(*symbol);
}

auto find_references(const mod::module_manager& manager, const located_span& definition)
    -> std::vector<located_span> {
    const reference_index index{manager};
    const auto            uses{index.uses_of(manager, definition)};
    return {uses.begin(), uses.end()};
}

} // namespace ghoti::lsp
