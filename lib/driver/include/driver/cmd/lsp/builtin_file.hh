#pragma once

#include <filesystem>
#include <string_view>

#include <stdx/option.hh>

namespace ghoti::lsp {

// A read-only cached file holding the compiler's `builtin` module so an editor can view it
[[nodiscard]] auto builtin_module_file(std::string_view source)
    -> stdx::option<std::filesystem::path>;

} // namespace ghoti::lsp
