#pragma once

#include <string>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

// Quick-fix `CodeAction[]` for the diagnostics the client reports in a `textDocument/codeAction`:
// each fix a diagnostic carries in its `data`, preferred when the compiler marked it the one
// obvious fix
[[nodiscard]] auto code_actions(const std::string& uri, json_view diagnostics)
    -> request_result<json>;

} // namespace ghoti::lsp
