#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/utility.hh>

namespace ghoti {

auto               set_env(const std::string& name, const std::string& value) -> void;
[[nodiscard]] auto get_env(const std::string& name) -> stdx::option<std::string_view>;

// A path from an environment variable made absolute against the working directory
[[nodiscard]] auto get_env_path(const std::string& name) -> stdx::option<std::filesystem::path>;

// The per-user directory the compiler keeps files in across runs: `GHOTI_CACHE_DIR` if set, else
// the platform's cache directory with `ghoti` under it. None when the environment names neither
[[nodiscard]] auto user_cache_dir() -> stdx::option<std::filesystem::path>;

// Whether the process exits as soon as its command is done, so freeing memory then only delays it
[[nodiscard]] auto skips_teardown() noexcept -> bool;
auto               skip_teardown() noexcept -> void;

// Owns a `T` that a process about to exit leaves to the OS, its destructor never run
template <typename T> class exit_kept {
  public:
    template <typename... Args>
    explicit exit_kept(Args&&... args) : held_{stdx::make_box<T>(std::forward<Args>(args)...)} {}
    ~exit_kept() {
        if (skips_teardown()) { DISCARD(held_.release()); }
    }
    MAKE_PINNED(exit_kept);

    [[nodiscard]] auto operator*() noexcept -> T& { return *held_; }

  private:
    stdx::box<T> held_;
};

} // namespace ghoti
