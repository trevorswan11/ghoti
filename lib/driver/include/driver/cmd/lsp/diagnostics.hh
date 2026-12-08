#pragma once

#include <filesystem>
#include <functional>
#include <utility>
#include <vector>

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

// The source of another file a label or note points into, for the client's column units
using source_text_lookup =
    std::function<stdx::option<const source_file&>(const std::filesystem::path&)>;

// Converts a module's diagnostics (if any) into a sorted LSP `Diagnostic[]` JSON array. The
// range is the primary span, labels and located notes become `relatedInformation`, and the
// unlocated notes are appended to the message
[[nodiscard]] auto to_lsp_diagnostics(const mod::module_t&      module,
                                      const source_text_lookup& lookup = {}) -> json;

// What an analysis reported in a module a layer under it holds, which it can't write into
struct layer_reports {
    sema::diagnostics errors{};
    sema::diagnostics warnings{};
};

// The same with what a layer over the module's own reported in it
[[nodiscard]] auto to_lsp_diagnostics(const mod::module_t&      module,
                                      const source_text_lookup& lookup,
                                      const layer_reports&      more) -> json;

// Each module's diagnostics, by path
using touched_modules = std::vector<std::pair<std::filesystem::path, json>>;

// A one-character range at `loc`, the start of the file when there is none
// `source` is the file the location is in, for the client's column units
[[nodiscard]] auto range_of(stdx::option<source_location> loc, const source_file& source) -> json;

// A real [start, end) range, for callers that have one
[[nodiscard]] auto range_of(source_span span, const source_file& source) -> json;

} // namespace ghoti::lsp
