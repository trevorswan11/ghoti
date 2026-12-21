#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/result.hh>

#include "ghoti/config.h"

namespace ghoti::mod {

// The environment variables that replace a shipped library file
inline constexpr std::array<std::string_view, 3> PATH_OVERRIDES{
    GHOTI_STDLIB_ENV, "GHOTI_START", "GHOTI_COMPILER_RT"};

// Each path override that is set names a file, or the message saying which one doesn't
[[nodiscard]] auto check_overrides() -> stdx::result<void, std::string>;

// The GHOTI_STDLIB file when it is set, else "lib/std/std.gh" searched up to 5 levels up
[[nodiscard]] auto find_stdlib() -> stdx::option<std::filesystem::path>;

// Resolves a path inside the shipped `lib` directory, searched the same way
// as the stdlib: next to an overridden GHOTI_STDLIB first, then up from the executable
[[nodiscard]] auto find_lib_path(const std::filesystem::path& relative)
    -> stdx::option<std::filesystem::path>;

// GHOTI_CLANG_INCLUDE when it is set, else `lib/clang/include` found like `find_lib_path`
[[nodiscard]] auto find_clang_include() -> stdx::option<std::filesystem::path>;

// The shipped MinGW runtimes' folder: GHOTI_MINGW_RUNTIME, else `lib/libc/mingw` like the others
[[nodiscard]] auto find_mingw_runtimes() -> stdx::option<std::filesystem::path>;

// The program entry code: the GHOTI_START file when it is set, else found like `find_lib_path`
[[nodiscard]] auto find_start() -> stdx::option<std::filesystem::path>;

// The `core` library `lib/core/core.gh`, found like `find_lib_path`
[[nodiscard]] auto find_core() -> stdx::option<std::filesystem::path>;

// The `build` module `lib/build/build.gh`, which a package's manifest is checked against
[[nodiscard]] auto find_build() -> stdx::option<std::filesystem::path>;

} // namespace ghoti::mod
