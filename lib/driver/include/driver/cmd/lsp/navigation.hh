#pragma once

#include <filesystem>
#include <vector>

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Where a name leads
struct navigation_target {
    located_span name;   // The name it's declared by
    located_span whole;  // The whole declaration around that name
    source_span  origin; // The span of the name asked about
};

// `target`'s declaration: imported file for imports/aliases, or self for non-symbols (`.len`)
[[nodiscard]] auto definition_target_at(const mod::module_manager& manager,
                                        const mod::module_t&       module,
                                        source_location target) -> stdx::option<navigation_target>;

// Type declaration for the name/expr at `target`, unwrapping pointers, slices, and arrays
[[nodiscard]] auto type_definition_at(const mod::module_manager& manager,
                                      const mod::module_t&       module,
                                      source_location target) -> stdx::option<navigation_target>;

// An `import "file.gh"` path's string and the file it names
struct import_link {
    source_span           at;
    std::filesystem::path target;
};

// Every import path in `module` that names a loaded file
[[nodiscard]] auto import_links(const mod::module_manager& manager, const mod::module_t& module)
    -> std::vector<import_link>;

} // namespace ghoti::lsp
