#pragma once

#include <filesystem>
#include <vector>

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Where a name leads: the name it's declared by, the whole declaration around that, and the span
// of the name asked about
struct navigation_target {
    located_span name;
    located_span whole;
    source_span  origin;
};

// The declaration the name at `target` stands for. An import alias or path leads to the file it
// imports, and a name that stands for no symbol, like `.len`, to itself
[[nodiscard]] auto definition_target_at(const mod::module_manager& manager,
                                        const mod::module_t&       module,
                                        source_location target) -> stdx::option<navigation_target>;

// The declaration of the type of the name or expression at `target`, through pointers, slices
// and arrays to what they hold
[[nodiscard]] auto type_definition_at(const mod::module_manager& manager,
                                      const mod::module_t&       module,
                                      source_location target) -> stdx::option<navigation_target>;

// An `import "file.gh"` path's string, and the file it names
struct import_link {
    source_span           at;
    std::filesystem::path target;
};

// Every import path in `module` that names a loaded file
[[nodiscard]] auto import_links(const mod::module_manager& manager, const mod::module_t& module)
    -> std::vector<import_link>;

} // namespace ghoti::lsp
