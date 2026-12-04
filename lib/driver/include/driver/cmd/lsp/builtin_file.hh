#pragma once

#include <filesystem>
#include <string_view>

#include <stdx/option.hh>

namespace ghoti::lsp {

// A real file holding `source`, the compiler's `builtin` module, so an editor can open what a
// definition inside it points at. It's written once into the user cache, named by a digest of
// `source` since the module's text depends on the target, and made read-only. None when it can't
// be written
[[nodiscard]] auto builtin_module_file(std::string_view source)
    -> stdx::option<std::filesystem::path>;

} // namespace ghoti::lsp
