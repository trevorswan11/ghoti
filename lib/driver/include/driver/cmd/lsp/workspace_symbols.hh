#pragma once

#include <string>
#include <string_view>
#include <vector>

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
};

// Every top-level declaration in `module`, for accumulation into a workspace-wide index
[[nodiscard]] auto module_workspace_symbols(const mod::module_t& module)
    -> std::vector<workspace_symbol_entry>;

// The most workspace symbols a query answers with, best matches first
inline constexpr usize MAX_WORKSPACE_SYMBOLS{1'000};

// How well `name` matches `query`, whose characters must all appear in it in order, ignoring case.
// None when they don't. A name equal to the query scores highest, then matches at the start of
// the name or of a word in it, and characters matched one after another
[[nodiscard]] auto fuzzy_score(std::string_view name, std::string_view query) -> stdx::option<i64>;

} // namespace ghoti::lsp
