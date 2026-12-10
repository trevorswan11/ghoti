#pragma once

#include <string_view>

#include <gsl/span>

#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// `FoldingRange[]` for `text`, read from its tokens so a file that doesn't parse still folds
[[nodiscard]] auto folding_ranges(std::string_view text) -> json;

// `SelectionRange[]` for each of `at`, from the innermost syntax around it out to the whole file
[[nodiscard]] auto selection_ranges(std::string_view text, gsl::span<const source_location> at)
    -> json;

} // namespace ghoti::lsp
