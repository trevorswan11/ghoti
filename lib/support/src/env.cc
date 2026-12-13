#include "support/env.hh"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <stdx/option.hh>
#include <stdx/string.hh>

#include "ghoti/config.h"

#if GHOTI_WINDOWS
#    include <sec_api/stdlib_s.h>
#else
#    include <stdlib.h>
#endif

namespace ghoti {

auto set_env(const std::string& name, const std::string& value) -> void {
#if GHOTI_WINDOWS
    ::_putenv_s(name.c_str(), value.c_str());
#else
    ::setenv(name.c_str(), value.c_str(), 1);
#endif
}

auto get_env(const std::string& name) -> stdx::option<std::string_view> {
    const auto* var{std::getenv(name.c_str())};
    if (!var) { return stdx::none; }
    return var;
}

namespace {

auto trim_env_value(std::string_view value) -> std::string_view {
    static constexpr std::string_view whitespace{" \t\r\n"};
    const auto                        first{value.find_first_not_of(whitespace)};
    if (first == std::string_view::npos) { return {}; }
    value = stdx::string::substr(value, first, value.find_last_not_of(whitespace) - first + 1);

    const auto quoted{value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
                      value.back() == value.front()};
    return quoted ? stdx::string::substr(value, 1, value.size() - 2) : value;
}

} // namespace

auto get_env_path(const std::string& name) -> stdx::option<std::filesystem::path> {
    const auto value{get_env(name)};
    if (!value) { return stdx::none; }
    const auto trimmed{trim_env_value(*value)};
    if (trimmed.empty()) { return stdx::none; }

    std::filesystem::path path{trimmed};
    std::error_code       ec;
    if (auto absolute{std::filesystem::absolute(path, ec)}; !ec) { path = std::move(absolute); }
    return path.lexically_normal();
}

auto user_cache_dir() -> stdx::option<std::filesystem::path> {
    if (const auto set{get_env_path("GHOTI_CACHE_DIR")}) { return *set; }
#if defined(_WIN32)
    if (const auto local{get_env_path("LOCALAPPDATA")}) { return *local / "ghoti" / "cache"; }
#elif defined(__APPLE__)
    if (const auto home{get_env_path("HOME")}) { return *home / "Library" / "Caches" / "ghoti"; }
#else
    if (const auto xdg{get_env_path("XDG_CACHE_HOME")}) { return *xdg / "ghoti"; }
    if (const auto home{get_env_path("HOME")}) { return *home / ".cache" / "ghoti"; }
#endif
    return stdx::none;
}

namespace { std::atomic<bool> SKIPS_TEARDOWN{false}; } // namespace

auto skips_teardown() noexcept -> bool { return SKIPS_TEARDOWN.load(std::memory_order_relaxed); }
auto skip_teardown() noexcept -> void { SKIPS_TEARDOWN.store(true, std::memory_order_relaxed); }

} // namespace ghoti
