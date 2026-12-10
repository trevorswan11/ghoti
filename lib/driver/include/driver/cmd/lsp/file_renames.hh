#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <gsl/span>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// A file or folder a client is about to move
struct moved_path {
    std::filesystem::path from;
    std::filesystem::path to;
};

// An import path string's text, between its quotes, and what it should read after the moves
struct import_edit {
    located_span at;
    std::string  text;
};

// Where `path` ends up after `moves`: the destination of a moved file, or the same place under a
// moved folder's destination
[[nodiscard]] auto moved_to(const std::filesystem::path& path, gsl::span<const moved_path> moves)
    -> std::filesystem::path;

// The import path edits that keep every `import "file.gh"` in `manager` naming the same file once
// `moves` happen, the moved files' own imports included
[[nodiscard]] auto import_edits(const mod::module_manager&  manager,
                                gsl::span<const moved_path> moves) -> std::vector<import_edit>;

} // namespace ghoti::lsp
