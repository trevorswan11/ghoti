#pragma once

#include "ast/id.hh"
#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "sema/context.hh"

namespace ghoti::lsp {

// A hint over the body of each `@cfg` arm of `module` that `ctx` leaves out in build
[[nodiscard]] auto inactive_cfg_hints(const mod::module_t& module, const sema::context& ctx)
    -> json;

// Whether the statement `id` of `module` is one that `ctx` leaves out
[[nodiscard]] auto
is_left_out(const mod::module_t& module, ast::node_id id, const sema::context& ctx) -> bool;

} // namespace ghoti::lsp
