#include "module/file_loader.hh"

#include <filesystem>
#include <fstream>
#include <ios>
#include <mutex>
#include <string>
#include <system_error>

#include <fmt/format.h>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ghoti/config.h"
#include "module/error.hh"
#include "support/path_utils.hh"

namespace ghoti::mod {

auto file_loader::load(const std::filesystem::path& path) -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    std::error_code ec;
    if (!path_utils::exists(path)) {
        return make_mod_err(fmt::format("Path '{}' does not exist", path.string()),
                            error::PATH_DOES_NOT_EXIST);
    }

    if (!std::filesystem::is_regular_file(path, ec)) {
        return make_mod_err(fmt::format("Path '{}' is not a file", path.string()),
                            error::PATH_IS_NOT_FILE);
    }

    // Read whole, since a text-mode stream translates line endings a character at a time
    std::ifstream file{path, std::ios::in | std::ios::binary};
    if (!file.is_open()) {
        return make_mod_err(fmt::format("Failed to open file at path: '{}'", path.string()),
                            error::FAILED_TO_OPEN_FILE);
    }
    const auto  size{std::filesystem::file_size(path, ec)};
    std::string text(ec ? 0 : static_cast<usize>(size), '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<usize>(file.gcount()));

#if GHOTI_WINDOWS
    // As a text-mode read would, `\r\n` reads as `\n`
    usize kept{0};
    for (usize i{0}; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') { continue; }
        text[kept++] = text[i];
    }
    text.resize(kept);
#endif
    return text;
}

auto file_loader::normalize(const std::filesystem::path& path)
    -> stdx::result<std::filesystem::path, error> {
    PROFILE_FUNCTION();
    {
        const std::scoped_lock guard{lock_};
        if (const auto known{known_.find(path)}; known != known_.end()) { return known->second; }
    }

    std::error_code ec;
    auto            canonical_path{std::filesystem::weakly_canonical(path, ec)};
    if (ec) { return stdx::err{error::NORMALIZATION_FAILED}; }
    const std::scoped_lock guard{lock_};
    known_.try_emplace(path, canonical_path);
    return canonical_path;
}

auto file_loader::holds(const std::filesystem::path& path) -> bool {
    return path_utils::is_file(path);
}

} // namespace ghoti::mod
