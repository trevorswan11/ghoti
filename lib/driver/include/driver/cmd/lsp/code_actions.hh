#pragma once

#include <string>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

// Quick-fix `CodeAction[]` for the diagnostics the client reports in a `textDocument/codeAction`,
// failing with `InvalidParams` on a diagnostic with no range
[[nodiscard]] auto code_actions(const std::string& uri, json_view diagnostics)
    -> request_result<json>;

// Quick fixes that edit a closure's capture clause, for a stale copy or a borrow that escapes
[[nodiscard]] auto capture_actions(const std::string&   uri,
                                   const mod::module_t& module,
                                   json_view            diagnostics) -> request_result<json>;

} // namespace ghoti::lsp
