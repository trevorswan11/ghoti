#pragma once

#include <string>

#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The `refactor.*` actions that apply to what `selection` covers in `module`: extract it to a
// variable or a function, inline the variable it's on, fill the initializer it's in with its
// missing fields, give the `impl` block it's in its missing methods, or turn the `if` chain it's
// on into a `match`
[[nodiscard]] auto refactor_actions(const mod::module_manager& manager,
                                    const sema::type_name_map& type_names,
                                    const mod::module_t&       module,
                                    const std::string&         uri,
                                    source_span                selection) -> json;

} // namespace ghoti::lsp
