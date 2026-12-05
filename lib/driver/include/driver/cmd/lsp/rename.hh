#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/references.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Whether a rename may change a file: one in a workspace folder or open in the editor
using editable_file = std::function<bool(const std::filesystem::path&)>;

// A symbol a rename edits completely: its declaration and every use the index found
struct rename_target {
    std::string               name;
    source_span               origin; // the identifier under the cursor
    located_span              definition;
    std::vector<located_span> references;
};

// The symbol at `target`, or why renaming it can't be trusted to edit every use, for the client to
// show. Kinds of symbols whose uses the index doesn't all record yet are refused, as are symbols
// with a declaration or use in a file `may_edit` rejects
[[nodiscard]] auto rename_target_at(const mod::module_manager& manager,
                                    const reference_index&     references,
                                    const mod::module_t&       module,
                                    source_location            target,
                                    const editable_file&       may_edit)
    -> stdx::result<rename_target, std::string>;

// Why `name` can't replace an identifier when it can't
[[nodiscard]] auto invalid_new_name(std::string_view name) -> stdx::option<std::string>;

} // namespace ghoti::lsp
