#pragma once

#include <string>
#include <vector>

#include "driver/cmd/lsp/snapshot.hh"

namespace ghoti::lsp {

// Where `layered` answers differently from `fresh`, an analysis of the same inputs from nothing.
// One line for each diagnostic or workspace symbol only one of them has, and for each sampled
// name the two type differently, as hover would show it, led by its file
[[nodiscard]] auto incremental_differences(analysis_snapshot& layered, analysis_snapshot& fresh)
    -> std::vector<std::string>;

} // namespace ghoti::lsp
