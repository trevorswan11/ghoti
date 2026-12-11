#pragma once

#include <string>
#include <vector>

#include "driver/cmd/lsp/snapshot.hh"

namespace ghoti::lsp {

// Where `layered` answers differently from `fresh`, an analysis of the same inputs from nothing
[[nodiscard]] auto incremental_differences(analysis_snapshot& layered, analysis_snapshot& fresh)
    -> std::vector<std::string>;

} // namespace ghoti::lsp
