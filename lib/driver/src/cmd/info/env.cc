#include "driver/cmd/info/env.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/target.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/runtime/compiler_rt.hh"
#include "compiler/target/triple.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/lsp/json.hh"
#include "ghoti/config.h"
#include "support/env.hh"
#include "support/file_cache.hh"
#include "support/subprocess.hh"

namespace ghoti::cmd {

namespace info {

namespace {

// A path that wasn't found prints as an empty value
[[nodiscard]] auto shown(const stdx::option<std::filesystem::path>& path) -> std::string {
    return path ? path->generic_string() : std::string{};
}

} // namespace

auto env_entries() -> std::vector<env_entry> {
    std::error_code ec;
    const auto      working{std::filesystem::current_path(ec)};
    return {
        {"version", GHOTI_VERSION_STR},
        {"git", GHOTI_GIT_INFO},
        {"build_mode", GHOTI_BUILD_MODE},
        {"llvm_version", std::string{codegen::llvm_version()}},
        {"host", target::host_triple()},
        {"exe", self_exe_path().generic_string()},
        {"std", shown(mod::find_stdlib())},
        {"start", shown(mod::find_start())},
        {"core", shown(mod::find_core())},
        {"build", shown(mod::find_build())},
        {"compiler_rt", shown(runtime::locate_compiler_rt(runtime::make_compiler_rt_options()))},
        {"c_headers", shown(mod::find_clang_include())},
        {"mingw_runtime", shown(mod::find_mingw_runtimes())},
        {"cache_dir", shown(user_cache_dir())},
        {"local_cache_dir", file_cache::local_dir(working).generic_string()},
    };
}

} // namespace info

auto env_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
    const auto entries{info::env_entries()};
    const auto unknown{[&](const std::string& name) {
        return clap::fatal(error_stream_,
                           fmt::format("'{}' is not a name 'ghoti env' prints", name),
                           clap::error::UNKNOWN_ENV_NAME);
    }};

    if (json_) {
        auto out = lsp::json::object();
        for (const auto& entry : entries) {
            if (names_.empty() || std::ranges::contains(names_, entry.name)) {
                out.set(entry.name, entry.value);
            }
        }
        for (const auto& name : names_) {
            if (!std::ranges::contains(entries, name, &info::env_entry::name)) {
                return unknown(name);
            }
        }
        fmt::println(out_stream_, "{}", out.dump());
        return {};
    }

    if (names_.empty()) {
        for (const auto& entry : entries) {
            fmt::println(out_stream_, "{}={}", entry.name, entry.value);
        }
        return {};
    }

    for (const auto& name : names_) {
        const auto at{std::ranges::find(entries, name, &info::env_entry::name)};
        if (at == entries.end()) { return unknown(name); }
        fmt::println(out_stream_, "{}", at->value);
    }
    return {};
}

} // namespace ghoti::cmd
