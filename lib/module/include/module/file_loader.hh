#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include <ankerl/unordered_dense.h>
#include <stdx/result.hh>

#include "module/error.hh"
#include "module/source_loader.hh"

namespace ghoti::mod {

class file_loader final : public source_loader {
  public:
    // Attempts to obtain the file's source code from disk and load it into memory
    [[nodiscard]] auto load(const std::filesystem::path& path)
        -> stdx::result<std::string, diagnostic> override;

    // Converts the path to its weakly canonical representation
    [[nodiscard]] auto normalize(const std::filesystem::path& path)
        -> stdx::result<std::filesystem::path, error> override;

    [[nodiscard]] auto holds(const std::filesystem::path& path) -> bool override;

  private:
    // Canonicalizing opens every component of a path, and each import asks more than once
    std::mutex                                                                 lock_;
    ankerl::unordered_dense::map<std::filesystem::path, std::filesystem::path> known_;
};

} // namespace ghoti::mod
