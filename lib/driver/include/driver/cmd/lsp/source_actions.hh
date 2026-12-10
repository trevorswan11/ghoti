#pragma once

#include <string>
#include <string_view>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

inline constexpr std::string_view ORGANIZE_IMPORTS_KIND{"source.organizeImports"};
inline constexpr std::string_view FIX_ALL_KIND{"source.fixAll"};

// The `source.organizeImports` action for `module`
[[nodiscard]] auto organize_imports_action(const mod::module_t& module,
                                           const std::string&   uri,
                                           json_view            diagnostics) -> json;

// The `source.fixAll` action applying the preferred fix of each of `diagnostics`
[[nodiscard]] auto fix_all_action(const std::string& uri, json_view diagnostics) -> json;

} // namespace ghoti::lsp
