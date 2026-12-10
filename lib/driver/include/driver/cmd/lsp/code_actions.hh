#pragma once

#include <string>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

// Quick-fix `CodeAction[]` for the diagnostics the client reports in a `textDocument/codeAction`
[[nodiscard]] auto code_actions(const std::string& uri, json_view diagnostics)
    -> request_result<json>;

} // namespace ghoti::lsp
