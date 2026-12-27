#pragma once

#include <filesystem>
#include <string>

#include <ankerl/unordered_dense.h>
#include <stdx/result.hh>

#include "module/error.hh"
#include "module/source_loader.hh"

namespace ghoti::mod {

// A mock loader used for in-memory files that can't be referenced relatively.
//
// The `core` library is read from disk since every program may import it.
class memory_loader final : public source_loader {
  public:
    // Add a file to the virtual file system. Allows overwriting
    auto add(const std::filesystem::path& path, const std::string& content) -> void;

    [[nodiscard]] auto load(const std::filesystem::path& path)
        -> stdx::result<std::string, diagnostic> override;

    [[nodiscard]] auto normalize(const std::filesystem::path& path)
        -> stdx::result<std::filesystem::path, error> override {
        return path.lexically_normal();
    }

    [[nodiscard]] auto holds(const std::filesystem::path& path) -> bool override;

  private:
    ankerl::unordered_dense::map<std::filesystem::path, std::string> files_;
};

} // namespace ghoti::mod
