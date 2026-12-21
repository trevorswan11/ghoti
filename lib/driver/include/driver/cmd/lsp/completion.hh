#pragma once

#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/types/names.hh"
#include "compiler/types/type.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// There's no dedicated Union kind, so unions map to Struct
enum class completion_kind : i32 {
    METHOD   = 2,
    FIELD    = 5,
    MODULE   = 9,
    FUNCTION = 3,
    VARIABLE = 6,
    KEYWORD  = 14,
    CONSTANT = 21,
    STRUCT   = 22,
    ENUM     = 13,
    PROPERTY = 10,
    MEMBER   = 20,
};

// The kind a declaration completes as, from what its value is written as
[[nodiscard]] auto completion_kind_of(const mod::module_t& module, const ast::decl_stmt& decl)
    -> completion_kind;

// Where an item sorts among the others, the nearest names first
enum class completion_rank : u8 {
    EXPECTED,  // A name of the type its place expects
    LOCAL,     // A local, a parameter or a capture
    MEMBER,    // What the type before the `.` declares itself
    INHERITED, // What an interface gives a type
    DECLARED,  // A declaration of the module
    MODULE,    // An imported module
    KEYWORD,
    BUILTIN,
    IMPORTABLE, // A declaration of a module the file doesn't name yet
};

// `item` with the `sortText` that puts it at `rank`
[[nodiscard]] auto ranked(json item, completion_rank rank) -> json;

// Marks `item` as `symbol`'s: the key `completionItem/resolve` finds it by, and its deprecation
auto attach_symbol(json& item, const sema::index::symbol_ref& symbol) -> void;
// The symbol an item's `data` names, as `attach_symbol` wrote it
[[nodiscard]] auto symbol_of_data(const mod::module_manager& manager, json_view data)
    -> stdx::option<sema::index::symbol_ref>;

// `item` with the documentation and detail left out of the list: a symbol's or a builtin's
[[nodiscard]] auto resolve_completion(const mod::module_manager&  manager,
                                      const types::type_name_map& type_names,
                                      json_view                   item,
                                      bool                        markdown = true) -> json;

// Makes each function of `items` insert its `(` as a snippet, unless one is already written
[[nodiscard]] auto
with_call_snippets(json_view items, std::string_view source, source_location target) -> json;

// Whether a declaration names a type, by analysis or else by what its value is written as
[[nodiscard]] auto declares_type(const mod::module_t& module, const ast::decl_stmt& decl) -> bool;

// Where a position sits inside an unclosed `@[...]` attribute list
struct attribute_context {
    // Set inside the parentheses of this attribute's arguments
    stdx::option<ast::attribute_kind> in_args_of{};
    // The identifier being typed (or hovered), possibly empty
    std::string_view word{};
    // The word directly follows a `.`
    bool after_dot{false};
};

[[nodiscard]] auto attribute_context_at(std::string_view source, source_location target)
    -> stdx::option<attribute_context>;

// Keyword, top-level-declaration, and local-scope `CompletionItem[]` candidates for `module`, or
// attribute names and arguments inside an `@[...]` list
[[nodiscard]] auto completion_items(const mod::module_t& module, source_location target) -> json;

// The same, at a position whose `context` is already known
[[nodiscard]] auto completion_items(const mod::module_t&             module,
                                    source_location                  target,
                                    const completion_context&        context,
                                    stdx::option<const types::type&> expected = stdx::none) -> json;

// The type the argument being written is passed as, when its call names a function by a path
[[nodiscard]] auto expected_argument_type(const mod::module_manager& manager,
                                          const mod::module_t&       module,
                                          source_location            target)
    -> stdx::option<const types::type&>;

} // namespace ghoti::lsp
