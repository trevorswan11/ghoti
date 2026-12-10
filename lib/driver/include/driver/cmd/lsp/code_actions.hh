#pragma once

#include <string>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

// Quick-fix `CodeAction[]` for the diagnostics the client reports in a `textDocument/codeAction`
[[nodiscard]] auto code_actions(const std::string& uri, json_view diagnostics)
    -> request_result<json>;

// For each undeclared name among `diagnostics` that a loaded module declares
[[nodiscard]] auto import_actions(const mod::module_manager& manager,
                                  const mod::module_t&       module,
                                  const std::string&         uri,
                                  json_view                  diagnostics) -> json;

} // namespace ghoti::lsp
