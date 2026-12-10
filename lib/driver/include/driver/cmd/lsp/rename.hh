#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Whether a rename may change a file: one in a workspace folder or open in the editor
using editable_file = std::function<bool(const std::filesystem::path&)>;

// What a rename edits: every symbol renamed together and every place each is written
struct rename_target {
    std::string  name;
    source_span  origin; // the identifier under the cursor
    located_span definition;
    // An interface member with each method implementing it, or the one symbol
    std::vector<sema::index::symbol_ref> family;
    // Each declaration and use of the family, once each
    std::vector<located_span> names;
    // The name inside backticks in the doc comments that talk about the family
    std::vector<located_span> doc_mentions;
    // `@field` strings spelling the name that analysis didn't tie to a field
    usize unresolved_field_strings{0};
};

// The symbol at `target` and what renaming it edits, or why it can't, for the client to show.
// A name with no symbol, one declared in `builtin` or named by an `@cfg` condition, and one with a
// declaration or use in a file `may_edit` rejects are refused
[[nodiscard]] auto rename_target_at(const mod::module_manager& manager,
                                    const reference_index&     references,
                                    const relation_index&      relations,
                                    const mod::module_t&       module,
                                    source_location            target,
                                    const editable_file&       may_edit)
    -> stdx::result<rename_target, std::string>;

// Why renaming `target` to `new_name` would change what a name means, if it would: a name the
// declaration's container already has, a use another symbol would capture, or a use of another
// symbol the renamed one would capture
[[nodiscard]] auto rename_conflict(const mod::module_manager& manager,
                                   const relation_index&      relations,
                                   const rename_target&       target,
                                   std::string_view new_name) -> stdx::option<std::string>;

// Why `name` can't replace an identifier when it can't
[[nodiscard]] auto invalid_new_name(std::string_view name) -> stdx::option<std::string>;

} // namespace ghoti::lsp
