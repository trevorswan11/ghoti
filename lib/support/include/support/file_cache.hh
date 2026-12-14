#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/utility.hh>

namespace ghoti::file_cache {

// The folder a project's own cache is kept in when nothing names another
constexpr std::string_view LOCAL_DIR_NAME{".ghoti-cache"};
// The file that marks the root of a package
constexpr std::string_view MANIFEST_NAME{"ghoti.gh"};
// Names the project's cache folder, over where it would otherwise be
constexpr std::string_view LOCAL_DIR_ENV{"GHOTI_LOCAL_CACHE_DIR"};

// The project `folder` belongs to: the nearest folder at or above it holding a manifest, else it
[[nodiscard]] auto project_root(const std::filesystem::path& folder) -> std::filesystem::path;

// Where a build started from `folder` keeps what it derives: `chosen`, else the environment's,
// else the cache folder at the project's root
[[nodiscard]] auto local_dir(const std::filesystem::path&               folder,
                             const stdx::option<std::filesystem::path>& chosen = stdx::none)
    -> std::filesystem::path;

// Makes `dir` with a `.gitignore` of its own, so a project never commits it
[[nodiscard]] auto prepare_local_dir(const std::filesystem::path& dir) -> bool;

// A file's size and write time before its path, which change when it is edited
[[nodiscard]] auto stamp_line(const std::filesystem::path& file) -> std::string;

// Whether `cached` is there and every file it was made from is as it was then
[[nodiscard]] auto is_current(const std::filesystem::path& cached) -> bool;

// The files `cached` was made from, as stored with it
[[nodiscard]] auto sources_of(const std::filesystem::path& cached)
    -> std::vector<std::filesystem::path>;

// Notes a hit, which pruning goes by, at most once a day
auto mark_used(const std::filesystem::path& cached) -> void;

// Stores the file at `built` as `cached` with the stamps of `sources`, never half written
auto store(const std::filesystem::path&           built,
           const std::filesystem::path&           cached,
           gsl::span<const std::filesystem::path> sources) -> bool;

// Stores `text` as `cached` the same way
auto store_text(std::string_view                       text,
                const std::filesystem::path&           cached,
                gsl::span<const std::filesystem::path> sources) -> bool;

// Deletes what `dir` holds that nothing has used for `age`
auto prune_unused(const std::filesystem::path& dir, std::chrono::hours age) -> void;

// Held by the one process making a cached file, so others wanting the same one wait for it
class build_lock {
  public:
    explicit build_lock(const std::filesystem::path& cached);
    ~build_lock();
    MAKE_PINNED(build_lock);

  private:
    [[nodiscard]] auto abandoned() const -> bool;

  private:
    std::filesystem::path path_;
    bool                  held_{false};
};

} // namespace ghoti::file_cache
