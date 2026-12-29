#include "driver/cmd/lsp/occurrences.hh"

#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/regions.hh"
#include "driver/cmd/lsp/relations.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// LSP's `DocumentHighlightKind`
enum class highlight_kind : u8 {
    READ  = 2,
    WRITE = 3,
};

} // namespace

auto classify(const mod::module_manager& manager, gsl::span<const located_span> uses)
    -> std::vector<classified_use> {
    PROFILE_FUNCTION();
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, use_kinds> kinds;
    std::vector<classified_use>                                                  out;
    for (const auto& use : uses) {
        const auto m{manager.find_loaded(use.path)};
        const auto name{m ? m->index.at(use.span.start) : stdx::none};
        if (!name) {
            out.emplace_back<classified_use>({.at = use, .kind = use_kind::READ});
            continue;
        }
        const auto& of{kinds.try_emplace(m.get(), *m).first->second};
        out.emplace_back<classified_use>({.at = use, .kind = of.of(*name)});
    }
    return out;
}

auto related_references(const mod::module_manager&     manager,
                        const reference_index&         references,
                        const relation_index&          relations,
                        const sema::index::symbol_ref& symbol,
                        bool                           declarations) -> std::vector<located_span> {
    PROFILE_FUNCTION();
    std::vector<located_span>                                     out;
    ankerl::unordered_dense::set<located_span, located_span_hash> listed;
    const auto                                                    add{[&](const located_span& at) {
        if (listed.insert(at).second) { out.emplace_back(at); }
    }};
    const auto take{[&](const sema::index::symbol_ref& of) {
        if (declarations) { add(location_of(of)); }
        for (const auto& use : references.uses_of(of)) { add(use); }
    }};

    // A call through a bound names the interface member, a call on a type its impl's method
    take(symbol);
    for (const auto& member : relations.implementing_members(symbol)) { take(member); }
    if (const auto required{interface_member_of(manager, symbol)}) { take(*required); }
    return out;
}

auto document_highlights(const mod::module_manager& manager,
                         const mod::module_t&       module,
                         source_location            target) -> json {
    PROFILE_FUNCTION();
    const auto symbol{symbol_at(manager, module, target)};
    if (!symbol) { return region_highlights(module, target); }
    const auto wanted{id_of(*symbol)};

    const use_kinds kinds{module};
    auto            out = json::array();
    for (const auto& name : module.index.occurrences()) {
        const auto now{name.symbol ? current_symbol(manager, *name.symbol) : stdx::none};
        if (!now || !(id_of(*now) == wanted)) { continue; }
        const auto kind{kinds.of(name)};
        const bool writes{kind == use_kind::DECLARATION || kind == use_kind::WRITE};
        out.push_back({
            {"range", range_of(name.span, module.source)},
            {"kind", std::to_underlying(writes ? highlight_kind::WRITE : highlight_kind::READ)},
        });
    }
    return out;
}

} // namespace ghoti::lsp
