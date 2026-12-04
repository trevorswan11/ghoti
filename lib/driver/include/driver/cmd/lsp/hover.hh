#pragma once

#include <nlohmann/json.hpp>
#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The `Hover` result for `target` in `module`: an attribute's signature, or the type, doc and
// declaration details of the identifier there. None when nothing there has a type
[[nodiscard]] auto hover_at(const mod::module_manager&  manager,
                            const sema::type_name_map& type_names,
                            const mod::module_t&       module,
                            source_location            target) -> stdx::option<nlohmann::json>;

} // namespace ghoti::lsp
