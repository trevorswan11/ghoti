#pragma once

#include <filesystem>
#include <string_view>

#include <stdx/result.hh>

#include "compiler/module/error.hh"

namespace ghoti::mod {

// Turns a C header into ghoti source for `import c`, which whatever links clang implements
class c_header_source {
  public:
    virtual ~c_header_source() = default;

    // The ghoti file declaring `header` as `importer_dir`'s files include it, linked from `library`
    [[nodiscard]] virtual auto translated(const std::filesystem::path& header,
                                          const std::filesystem::path& importer_dir,
                                          std::string_view             library)
        -> stdx::result<std::filesystem::path, diagnostic> = 0;
};

} // namespace ghoti::mod
