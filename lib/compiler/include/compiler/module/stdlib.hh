#pragma once

#include <filesystem>

#include <stdx/option.hh>

namespace ghoti::mod {

// Searches for `std.gh` from the GHOTI_STDLIB environment variable.
// If this path cannot be resolved, searches up to 5 levels up for "lib/std/std.gh"
[[nodiscard]] auto find_stdlib() -> stdx::option<std::filesystem::path>;

// Resolves a path inside the shipped `lib` directory, searched the same way
// as the stdlib: next to an overridden GHOTI_STDLIB first, then up from the executable
[[nodiscard]] auto find_lib_path(const std::filesystem::path& relative)
    -> stdx::option<std::filesystem::path>;

// The program entry code `lib/std/start.gh`: GHOTI_START, else found like `find_lib_path`
[[nodiscard]] auto find_start() -> stdx::option<std::filesystem::path>;

// The `core` library `lib/core/core.gh`, found like `find_lib_path`
[[nodiscard]] auto find_core() -> stdx::option<std::filesystem::path>;

} // namespace ghoti::mod
