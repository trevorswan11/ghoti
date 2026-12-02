#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "compiler/module/module.hh"

namespace ghoti::lsp {

// Quick-fix `CodeAction[]` for the diagnostics the client reports in a `textDocument/codeAction`
[[nodiscard]] auto code_actions(const std::string& uri, const nlohmann::json& diagnostics)
    -> nlohmann::json;

// Quick fixes that edit a closure's capture clause, for a stale copy or a borrow that escapes
[[nodiscard]] auto capture_actions(const std::string&    uri,
                                   const mod::module_t&  module,
                                   const nlohmann::json& diagnostics) -> nlohmann::json;

} // namespace ghoti::lsp
