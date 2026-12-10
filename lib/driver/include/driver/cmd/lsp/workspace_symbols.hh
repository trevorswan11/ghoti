#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/document_symbols.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// One top-level declaration, indexed by document_store across every module it has touched
struct workspace_symbol_entry {
    std::string name;
    symbol_kind kind;
    source_span range;
    // The declaration holding it, empty at the top level
    std::string container{};
};

using workspace_map =
    ankerl::unordered_dense::map<std::filesystem::path, std::vector<workspace_symbol_entry>>;

// Every declaration in `module` and every member, field and variant of its types, without its
// imports and tests, for accumulation into a workspace-wide index
[[nodiscard]] auto module_workspace_symbols(const mod::module_t& module)
    -> std::vector<workspace_symbol_entry>;

// The most workspace symbols a query answers with, best matches first
inline constexpr usize MAX_WORKSPACE_SYMBOLS{1'000};

} // namespace ghoti::lsp
