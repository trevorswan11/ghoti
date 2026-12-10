#pragma once

#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The `SemanticTokensLegend` the server announces, which the token numbers index
[[nodiscard]] auto semantic_tokens_legend() -> json;

// The encoded tokens of the names in `module`, five numbers each, only those in `range` when set
[[nodiscard]] auto semantic_tokens(const mod::module_manager& manager,
                                   const mod::module_t&       module,
                                   stdx::option<source_span>  range) -> std::vector<u32>;

// Encoded tokens as the JSON array a response carries
[[nodiscard]] auto token_data(const std::vector<u32>& data) -> json;

// `SemanticTokensEdit[]` turning `before` into `after`: one edit, or none when they're the same
[[nodiscard]] auto semantic_token_edits(const std::vector<u32>& before,
                                        const std::vector<u32>& after) -> json;

} // namespace ghoti::lsp
