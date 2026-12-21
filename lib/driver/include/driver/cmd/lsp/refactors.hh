#pragma once

#include <string>

#include "compiler/module/module.hh"
#include "compiler/types/names.hh"
#include "compiler/types/type.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The `refactor.*` actions that apply to what `selection` covers in `module`
[[nodiscard]] auto refactor_actions(const mod::module_manager&  manager,
                                    const types::type_name_map& type_names,
                                    const mod::module_t&        module,
                                    const std::string&          uri,
                                    source_span                 selection) -> json;

} // namespace ghoti::lsp
