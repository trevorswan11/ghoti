#pragma once

#include <vector>

#include <gsl/span>

#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// A use of a symbol and what it does with it
struct classified_use {
    located_span at;
    use_kind     kind;
};

// What each of `uses` does with its symbol, read from each file's syntax once
[[nodiscard]] auto classify(const mod::module_manager& manager, gsl::span<const located_span> uses)
    -> std::vector<classified_use>;

// What `textDocument/references` lists for `symbol`: its uses, then for an interface member each
// implementing method and its uses, or for an impl's method the interface member and its uses.
// Declarations are listed when `declarations` asks, each place once
[[nodiscard]] auto related_references(const mod::module_manager&     manager,
                                      const reference_index&         references,
                                      const relation_index&          relations,
                                      const sema::index::symbol_ref& symbol,
                                      bool declarations) -> std::vector<located_span>;

// The `DocumentHighlight`s of the symbol named at `target`: every name in `module` that stands for
// it, a declaration or an assignment as a write and anything else as a read
[[nodiscard]] auto document_highlights(const mod::module_manager& manager,
                                       const mod::module_t&       module,
                                       source_location            target) -> json;

} // namespace ghoti::lsp
