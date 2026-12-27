#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>

#include "module/error.hh"
#include "module/source_loader.hh"

namespace ghoti::mod {

// Prefers in-memory overlays and falls back to disk otherwise
class overlay_loader final : public source_loader {
  public:
    // Adds/overwrites an overlay for the path, taking priority over its on-disk contents
    [[nodiscard]] auto add(const std::filesystem::path& path, const std::string& content)
        -> stdx::result<void, error>;

    // Drops the overlay for the path, reverting future loads to its on-disk contents
    auto remove(const std::filesystem::path& path) -> void;

    // The overlay's text for a normalized path, if it has one
    [[nodiscard]] auto overlay_of(const std::filesystem::path& normalized) const
        -> stdx::option<const std::string&>;

    // Every overlaid path, normalized
    [[nodiscard]] auto overlaid_paths() const -> std::vector<std::filesystem::path>;

    [[nodiscard]] auto load(const std::filesystem::path& path)
        -> stdx::result<std::string, diagnostic> override;

    // Canonical, remembered for every copy of this loader, since canonicalizing touches fs
    [[nodiscard]] auto normalize(const std::filesystem::path& path)
        -> stdx::result<std::filesystem::path, error> override;

    [[nodiscard]] auto holds(const std::filesystem::path& path) -> bool override;

    [[nodiscard]] auto stamp_of(const std::filesystem::path& path)
        -> stdx::option<file_stamp> override;

  private:
    // Each path's canonical form, shared by copies of a loader, which may be on other threads
    struct canonical_paths {
        std::mutex                                                                 lock;
        ankerl::unordered_dense::map<std::filesystem::path, std::filesystem::path> known;
    };

  private:
    // Shared, so a copy of the loader for another thread doesn't copy every open document's text
    ankerl::unordered_dense::map<std::filesystem::path, stdx::rc<const std::string>> overlays_;
    stdx::rc<canonical_paths> canonical_{stdx::make_rc<canonical_paths>()};
};

} // namespace ghoti::mod
