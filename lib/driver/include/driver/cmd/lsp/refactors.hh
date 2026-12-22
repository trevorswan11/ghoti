#pragma once

#include <string>

#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

// The `refactor.*` actions that apply to what `selection` covers in `module`
[[nodiscard]] auto refactor_actions(const mod::module_manager&  manager,
                                    const types::type_name_map& type_names,
                                    const mod::module_t&        module,
                                    const std::string&          uri,
                                    source_span                 selection) -> json;

} // namespace ghoti::lsp
