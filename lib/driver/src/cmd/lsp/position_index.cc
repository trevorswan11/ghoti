#include "driver/cmd/lsp/position_index.hh"

#include <algorithm>

#include <stdx/option.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

auto identifier_at(const mod::module_t& module, source_location target)
    -> stdx::option<ast::node_id> {
    const auto& positions{module.identifier_positions};
    const auto  start_of{[&module](ast::node_id id) { return module.ast.location_of(id); }};

    // The last identifier starting at or before `target`, then the first of those starting there
    const auto after{std::ranges::upper_bound(positions, target, {}, start_of)};
    if (after == positions.begin()) { return stdx::none; }
    const auto start{start_of(*std::prev(after))};
    const auto first{std::ranges::lower_bound(positions, start, {}, start_of)};

    const auto end{module.ast.end_location_of(*first)};
    if (start.line != target.line || target.column >= end.column) { return stdx::none; }
    return *first;
}

} // namespace ghoti::lsp
