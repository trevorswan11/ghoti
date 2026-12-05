#include "driver/cmd/lsp/references.hh"

#include <algorithm>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

auto definition_location_at(const mod::module_t& module, source_location target)
    -> stdx::option<located_span> {
    PROFILE_FUNCTION();
    const auto id{identifier_at(module, target)};
    if (!id) { return stdx::none; }
    if (const auto def{module.get_identifier_definition(*id)}) { return def; }

    // Not a reference, so `id` must be a declaration name; it's its own canonical span
    return located_span{module.path,
                        {module.ast.location_of(*id), module.ast.end_location_of(*id)}};
}

reference_index::reference_index(const mod::module_manager& manager) {
    PROFILE_FUNCTION();
    for (const auto& [path, mod] : manager) {
        for (const auto id : mod->identifier_positions) {
            const auto def{mod->get_identifier_definition(id)};
            if (!def) { continue; }
            uses_[*def].emplace_back(located_span{
                .path = path,
                .span = {mod->ast.location_of(id), mod->ast.end_location_of(id)},
            });
        }
    }

    // A defaulted parameter's wrappers each repeat its default expression, so a span can recur.
    // Each module's positions are sorted, so a repeat follows the span it repeats
    for (auto& [definition, uses] : uses_) {
        const auto repeated{std::ranges::unique(uses)};
        uses.erase(repeated.begin(), repeated.end());
    }
}

auto reference_index::uses_of(const located_span& definition) const
    -> gsl::span<const located_span> {
    const auto found{uses_.find(definition)};
    if (found == uses_.end()) { return {}; }
    return found->second;
}

auto find_references(const mod::module_manager& manager, const located_span& definition)
    -> std::vector<located_span> {
    const reference_index index{manager};
    const auto            uses{index.uses_of(definition)};
    return {uses.begin(), uses.end()};
}

} // namespace ghoti::lsp
