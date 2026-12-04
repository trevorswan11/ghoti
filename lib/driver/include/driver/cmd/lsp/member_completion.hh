#pragma once

#include <nlohmann/json.hpp>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// After `x.` in a generic function whose parameter `x` has a type bounded by `where T: I` or
// written `impl I`: the methods and constants of `I` and of every interface it requires. Null when
// `target` isn't after such a receiver
[[nodiscard]] auto bound_member_completions(const mod::module_manager& manager,
                                            const mod::module_t&       module,
                                            source_location            target) -> nlohmann::json;

} // namespace ghoti::lsp
