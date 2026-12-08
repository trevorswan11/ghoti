#pragma once

#include <string>
#include <vector>

#include "driver/cmd/lsp/snapshot.hh"

namespace ghoti::lsp {

// Where `layered` answers differently from `fresh`, an analysis of the same inputs from nothing.
// One line for each diagnostic or workspace symbol only one of them has, led by its file
[[nodiscard]] auto incremental_differences(const analysis_snapshot& layered,
                                           const analysis_snapshot& fresh)
    -> std::vector<std::string>;

} // namespace ghoti::lsp
