#include "module/stdlib.hh"

#include <filesystem>
#include <string>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ghoti/config.h"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"

namespace ghoti::mod {

auto check_overrides() -> stdx::result<void, std::string> {
    for (const auto name : PATH_OVERRIDES) {
        const auto path{get_env_path(std::string{name})};
        if (path && !path_utils::is_file(*path)) {
            // std's root was `std.gh` once, and settings outlive that
            const auto root{path->parent_path() / path_utils::DIRECTORY_MODULE};
            if (path_utils::is_file(root)) {
                return stdx::err{fmt::format("{} is set to '{}', which is not a file; std's root "
                                             "is '{}'",
                                             name,
                                             path->string(),
                                             root.string())};
            }
            return stdx::err{fmt::format("{} is set to '{}', which is not a file; point it at "
                                         "a file or unset it to use the shipped library",
                                         name,
                                         path->string())};
        }
    }

    return {};
}

auto find_stdlib() -> stdx::option<std::filesystem::path> {
    // A set override is used or nothing is, never quietly replaced by the shipped one
    if (auto env_path{get_env_path(GHOTI_STDLIB_ENV)}) {
        if (path_utils::is_file(*env_path)) { return env_path; }
        return stdx::none;
    }

    auto found{find_lib_path("std/mod.gh")};
    if (found && path_utils::is_file(*found)) { return found; }
    return stdx::none;
}

auto find_start() -> stdx::option<std::filesystem::path> {
    if (auto env_path{get_env_path("GHOTI_START")}) {
        if (path_utils::is_file(*env_path)) { return env_path; }
        return stdx::none;
    }
    return find_lib_path("std/start.gh");
}

auto find_core() -> stdx::option<std::filesystem::path> {
    auto found{find_lib_path("core/core.gh")};
    if (found && path_utils::is_file(*found)) { return found; }
    return stdx::none;
}

auto find_build() -> stdx::option<std::filesystem::path> {
    auto found{find_lib_path("build/build.gh")};
    if (found && path_utils::is_file(*found)) { return found; }
    return stdx::none;
}

auto find_clang_include() -> stdx::option<std::filesystem::path> {
    if (auto env_path{get_env_path("GHOTI_CLANG_INCLUDE")}) {
        if (path_utils::exists(*env_path)) { return env_path; }
        return stdx::none;
    }
    return find_lib_path("clang/include");
}

auto find_mingw_runtimes() -> stdx::option<std::filesystem::path> {
    if (auto env_path{get_env_path("GHOTI_MINGW_RUNTIME")}) {
        if (path_utils::exists(*env_path)) { return env_path; }
        return stdx::none;
    }
    return find_lib_path(std::filesystem::path{"libc"} / "mingw");
}

auto find_lib_path(const std::filesystem::path& relative) -> stdx::option<std::filesystem::path> {
    // An overridden stdlib sits at `<lib>/std/mod.gh`, so its `lib` holds the other resources too
    if (const auto env_path{get_env_path(GHOTI_STDLIB_ENV)}) {
        if (!path_utils::is_file(*env_path)) { return stdx::none; }
        auto candidate{env_path->parent_path().parent_path() / relative};
        if (path_utils::exists(candidate)) { return candidate; }
    }

    const auto self{self_exe_path()};
    auto       cur_dir{self.parent_path()};
    for (i32 depth{0}; depth <= GHOTI_STDLIB_MAX_SEARCH_DEPTH; ++depth) {
        auto candidate{cur_dir / "lib" / relative};
        if (path_utils::exists(candidate)) { return candidate; }
        if (!cur_dir.has_parent_path() || cur_dir == cur_dir.parent_path()) { break; }
        cur_dir = cur_dir.parent_path();
    }

    return stdx::none;
}

} // namespace ghoti::mod
