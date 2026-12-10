#pragma once

#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// A hint over the body of each `@cfg` arm of `module` that the configuration `ctx` builds for
// leaves out, tagged unnecessary so a client fades it. A chain whose predicates don't evaluate
// gets none
[[nodiscard]] auto inactive_cfg_hints(const mod::module_t& module, const sema::context& ctx)
    -> json;

} // namespace ghoti::lsp
