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

// A `.|name|` pattern field the rename reaches, which becomes `.field = |binding|` once the two
// names differ
struct shorthand_split {
    located_span    name;      // the name, which the field and the binding share
    source_location after_dot; // where `field = ` goes
    std::string     field;     // the field's name as written
    bool            renames_field{false};
};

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
    // The `.|name|` fields among `names`
    std::vector<shorthand_split> shorthands{};
};

// The symbol at `target` and what renaming it edits, or why it can't, for the client to show
[[nodiscard]] auto rename_target_at(const mod::module_manager& manager,
                                    const reference_index&     references,
                                    const relation_index&      relations,
                                    const mod::module_t&       module,
                                    source_location            target,
                                    const editable_file&       may_edit)
    -> stdx::result<rename_target, std::string>;

// One change a rename makes: `text` in place of `at`, which may be empty to insert
struct rename_edit {
    located_span at;
    std::string  text;
};

// The edits renaming `target` to `new_name` makes, a `.|name|` split where the names part ways
[[nodiscard]] auto rename_edits(const rename_target& target, std::string_view new_name)
    -> std::vector<rename_edit>;

// Why renaming `target` to `new_name` would change what a name means, if it would
[[nodiscard]] auto rename_conflict(const mod::module_manager& manager,
                                   const relation_index&      relations,
                                   const rename_target&       target,
                                   std::string_view new_name) -> stdx::option<std::string>;

// Why `name` can't replace an identifier when it can't
[[nodiscard]] auto invalid_new_name(std::string_view name) -> stdx::option<std::string>;

} // namespace ghoti::lsp
