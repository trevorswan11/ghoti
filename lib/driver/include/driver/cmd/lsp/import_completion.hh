#pragma once

#include <string_view>

#include <stdx/option.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "sema/context.hh"

namespace ghoti::lsp {

// Inside an `import`'s string: the folders and `.gh` files the path written so far can go on to
[[nodiscard]] auto import_path_completions(const mod::module_t&      module,
                                           const completion_context& context) -> json;

// The names `import name;` takes: `std`, and each folder beside `module` that holds a `mod.gh`
[[nodiscard]] auto import_name_completions(const mod::module_manager& manager,
                                           const mod::module_t&       module) -> json;

// The public declarations of loaded modules that match the word typed and `module` can't name
// bare: each inserts its path past no import `ctx` leaves out, and the `import` that path needs
[[nodiscard]] auto importable_completions(const mod::module_manager&         manager,
                                          const mod::module_t&               module,
                                          const completion_context&          context,
                                          stdx::option<const sema::context&> ctx = stdx::none)
    -> json;

// `items` as a `CompletionList`, cut to the best matches of `word` when there are too many
[[nodiscard]] auto completion_list(json_view items, std::string_view word, bool incomplete) -> json;

} // namespace ghoti::lsp
