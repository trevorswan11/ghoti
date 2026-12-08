#include "driver/cmd/lsp/carried.hh"

#include <algorithm>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "compiler/module/text_shift.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The indices of one AST pool's entries written outside the changed bodies, in parse order
template <typename OffsetAt, typename Inside>
[[nodiscard]] auto written_outside(usize count, const OffsetAt& offset_at, const Inside& inside)
    -> std::vector<usize> {
    std::vector<usize> outside;
    for (usize i{0}; i < count; ++i) {
        if (!inside(offset_at(i))) { outside.emplace_back(i); }
    }
    return outside;
}

// Each pool's entries outside the changed bodies, the old ones beside the new
struct lined_up {
    std::vector<usize> old_nodes;
    std::vector<usize> new_nodes;
    std::vector<usize> old_types;
    std::vector<usize> new_types;
};

[[nodiscard]] auto line_up(const mod::module_t&   before,
                           const mod::module_t&   after,
                           const mod::text_shift& shift) -> stdx::option<lined_up> {
    const auto in_old{[&](usize offset) { return shift.in_old_body(offset); }};
    const auto in_new{[&](usize offset) { return shift.in_new_body(offset); }};
    const auto old_sizes{before.ast.get_pool_sizes()};
    const auto new_sizes{after.ast.get_pool_sizes()};
    lined_up   pairs{
        .old_nodes = written_outside(
            old_sizes.nodes_size,
            [&](usize i) { return before.source.offset_of(before.ast.node_location_at(i)); },
            in_old),
        .new_nodes = written_outside(
            new_sizes.nodes_size,
            [&](usize i) { return after.source.offset_of(after.ast.node_location_at(i)); },
            in_new),
        .old_types = written_outside(
            old_sizes.types_size,
            [&](usize i) { return before.source.offset_of(before.ast.type_location_at(i)); },
            in_old),
        .new_types = written_outside(
            new_sizes.types_size,
            [&](usize i) { return after.source.offset_of(after.ast.type_location_at(i)); },
            in_new),
    };
    if (pairs.old_nodes.size() != pairs.new_nodes.size() ||
        pairs.old_types.size() != pairs.new_types.size()) {
        return stdx::none;
    }
    return pairs;
}

// Copies each old entry of a table to its new slot, unless the new analysis already filled it
template <typename Table, typename Moved>
auto carry_table(const Table&           from,
                 Table&                 to,
                 gsl::span<const usize> old_at,
                 gsl::span<const usize> new_at,
                 const Moved&           moved) -> void {
    for (usize i{0}; i < old_at.size(); ++i) {
        if (old_at[i] >= from.values.size() || new_at[i] >= to.values.size()) { continue; }
        const auto& was{from.values[old_at[i]]};
        auto&       is{to.values[new_at[i]]};
        if (was && !is) { is.emplace(moved(*was)); }
    }
}

} // namespace

auto carried(const sema::diagnostic&    diagnostic,
             const mod::module_t&       before,
             const mod::module_t&       after,
             const mod::text_shift&     shift,
             const mod::module_manager& manager) -> stdx::option<sema::diagnostic> {
    auto       moved{diagnostic};
    const auto span{diagnostic.get_span()};
    const auto origin{diagnostic.origin()};
    // Text another module holds stays where it is unless that one was revised too
    if (origin && origin.get() != &before) {
        if (span) {
            moved.set_span(manager.current(before, {.path = origin->path, .span = *span}).span);
        }
        return moved;
    }

    if (origin) { moved.set_origin(after); }
    if (!span) { return moved; }
    const auto now{shift.to_after(*span)};
    if (!now) { return stdx::none; }
    moved.set_span(*now);
    return moved;
}

auto carry_results(const mod::module_t&       before,
                   mod::module_t&             after,
                   const mod::text_shift&     shift,
                   const mod::module_manager& manager) -> bool {
    PROFILE_FUNCTION();
    const auto pairs{line_up(before, after, shift)};
    if (!pairs) { return false; }

    const auto  same{[](auto& value) -> auto& { return value; }};
    const auto  placed{[&](const located_span& at) { return manager.current(before, at); }};
    const auto& from{before.sema_side_tables};
    auto&       to{after.sema_side_tables};
    carry_table(from.node_types, to.node_types, pairs->old_nodes, pairs->new_nodes, same);
    carry_table(from.explicit_types, to.explicit_types, pairs->old_types, pairs->new_types, same);
    carry_table(from.identifier_definitions,
                to.identifier_definitions,
                pairs->old_nodes,
                pairs->new_nodes,
                placed);
    carry_table(from.explicit_type_definitions,
                to.explicit_type_definitions,
                pairs->old_types,
                pairs->new_types,
                placed);
    carry_table(from.identifier_declarations,
                to.identifier_declarations,
                pairs->old_nodes,
                pairs->new_nodes,
                same);
    carry_table(from.explicit_type_declarations,
                to.explicit_type_declarations,
                pairs->old_types,
                pairs->new_types,
                same);

    // An identifier keeps its kind, so its new id differs from the old only by its index
    ankerl::unordered_dense::map<usize, usize> now_at;
    for (usize i{0}; i < pairs->old_nodes.size(); ++i) {
        now_at.emplace(pairs->old_nodes[i], pairs->new_nodes[i]);
    }
    auto& positions{after.identifier_positions};
    for (const auto id : before.identifier_positions) {
        const auto found{now_at.find(id.get_index())};
        if (found == now_at.end()) { continue; }
        ast::node_id moved{id.get_kind(), id.get_token_type(), found->second};
        if (const auto builtin{id.get_builtin()}) { moved.set_builtin(*builtin); }
        positions.emplace_back(moved);
    }
    sema::astgen::order_positions(after);

    // What the parent reported outside the changed bodies still holds
    sema::diagnostics kept{};
    if (const auto old{before.diagnostics.as_opt<sema::diagnostics>()}) {
        for (const auto& d : *old) {
            if (auto moved{carried(d, before, after, shift, manager)}) {
                kept.emplace_back(std::move(*moved));
            }
        }
    }
    after.absorb_sema_diagnostics(std::move(kept));
    for (const auto& w : before.warnings) {
        if (auto moved{carried(w, before, after, shift, manager)}) {
            after.warnings.emplace_back(std::move(*moved));
        }
    }
    after.warnings.remove_duplicates();
    return true;
}

} // namespace ghoti::lsp
