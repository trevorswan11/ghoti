#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <stdx/option.hh>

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

} // namespace ghoti
