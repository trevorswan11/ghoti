#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include <stdx/option.hh>
#include <stdx/result.hh>

#include "module/error.hh"

namespace ghoti::mod {

// When a file on disk was last written and how big it is, which change whenever its text does
struct file_stamp {
    std::filesystem::file_time_type written;
    std::uintmax_t                  size{0};

    auto operator==(const file_stamp&) const noexcept -> bool = default;
};

class source_loader {
  public:
    virtual ~source_loader() = default;
    [[nodiscard]] virtual auto load(const std::filesystem::path& path)
        -> stdx::result<std::string, diagnostic> = 0;

    // Normalizes the path to behave as required by the loader
    [[nodiscard]] virtual auto normalize(const std::filesystem::path& path)
        -> stdx::result<std::filesystem::path, error> = 0;

    // Whether `load` would find a file at the normalized `path`
    [[nodiscard]] virtual auto holds(const std::filesystem::path& path) -> bool = 0;

    // The stamp of the file on disk `load` would read for `path` to prevent re-reads from disk
    // None when its text doesn't come from disk, or the loader doesn't say
    [[nodiscard]] virtual auto stamp_of(const std::filesystem::path&) -> stdx::option<file_stamp> {
        return stdx::none;
    }
};

} // namespace ghoti::mod
