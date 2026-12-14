#pragma once

#include <filesystem>

#include <stdx/result.hh>

#include "compiler/module/error.hh"

namespace ghoti::mod {

// Turns a C header into ghoti source for `import c`, which whatever links clang implements
class c_header_source {
  public:
    virtual ~c_header_source() = default;

    // The ghoti file declaring what `header` does, as a file in `importer_dir` includes it. The
    // same header read the same way is always the same file, so it is one module
    [[nodiscard]] virtual auto translated(const std::filesystem::path& header,
                                          const std::filesystem::path& importer_dir)
        -> stdx::result<std::filesystem::path, diagnostic> = 0;
};

} // namespace ghoti::mod
