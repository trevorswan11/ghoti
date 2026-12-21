#pragma once

#include <string>

#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/names.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The `refactor.*` actions that apply to what `selection` covers in `module`
[[nodiscard]] auto refactor_actions(const mod::module_manager& manager,
                                    const sema::type_name_map& type_names,
                                    const mod::module_t&       module,
                                    const std::string&         uri,
                                    source_span                selection) -> json;

} // namespace ghoti::lsp
