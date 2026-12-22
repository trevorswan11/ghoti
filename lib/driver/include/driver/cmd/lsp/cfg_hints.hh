#pragma once

#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "sema/context.hh"

namespace ghoti::lsp {

// A hint over the body of each `@cfg` arm of `module` that `ctx` leaves out in build
[[nodiscard]] auto inactive_cfg_hints(const mod::module_t& module, const sema::context& ctx)
    -> json;

} // namespace ghoti::lsp
