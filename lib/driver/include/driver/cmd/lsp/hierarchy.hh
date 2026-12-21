#pragma once

#include <string>
#include <vector>

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// A function or a type as a hierarchy item shows it
struct hierarchy_entry {
    sema::index::symbol_ref symbol;
    std::string             name;
    symbol_kind             kind;
    std::string             detail;
    located_span            whole; // the declaration
    located_span            named; // its name
};

// A caller or a callee, with where each call is written
struct hierarchy_call {
    hierarchy_entry           entry;
    std::vector<located_span> at;
};

// The function or method a call hierarchy starts from, when `symbol` declares one
[[nodiscard]] auto call_entry(const sema::index::symbol_ref& symbol)
    -> stdx::option<hierarchy_entry>;

// The functions calling `symbol`, each with its calls of it
[[nodiscard]] auto incoming_calls(const mod::module_manager&     manager,
                                  const reference_index&         references,
                                  const sema::index::symbol_ref& symbol)
    -> std::vector<hierarchy_call>;

// The functions `symbol`'s body calls, each with where it calls them
[[nodiscard]] auto outgoing_calls(const mod::module_manager&     manager,
                                  const sema::index::symbol_ref& symbol)
    -> std::vector<hierarchy_call>;

// The struct, union, enum or interface a type hierarchy starts from, when `symbol` declares one
[[nodiscard]] auto type_entry(const sema::index::symbol_ref& symbol)
    -> stdx::option<hierarchy_entry>;

// An interface's requirements, or the interfaces a type's impls implement
[[nodiscard]] auto supertypes(const mod::module_manager&     manager,
                              const relation_index&          relations,
                              const sema::index::symbol_ref& symbol)
    -> std::vector<hierarchy_entry>;

// The types implementing an interface and the interfaces requiring it
[[nodiscard]] auto subtypes(const mod::module_manager&     manager,
                            const relation_index&          relations,
                            const sema::index::symbol_ref& symbol) -> std::vector<hierarchy_entry>;

} // namespace ghoti::lsp
