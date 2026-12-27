#include "module/overlay_loader.hh"

#include <filesystem>
#include <fstream>
#include <ios>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "module/error.hh"
#include "module/source_loader.hh"
#include "support/path_utils.hh"

namespace ghoti::mod {

auto overlay_loader::add(const std::filesystem::path& path, const std::string& content)
    -> stdx::result<void, error> {
    PROFILE_FUNCTION();
    const auto normalized{TRY(normalize(path))};
    overlays_.insert_or_assign(normalized, stdx::make_rc<const std::string>(content));
    return {};
}

auto overlay_loader::remove(const std::filesystem::path& path) -> void {
    PROFILE_FUNCTION();
    if (const auto normalized{normalize(path)}) { overlays_.erase(*normalized); }
}

auto overlay_loader::overlay_of(const std::filesystem::path& normalized) const
    -> stdx::option<const std::string&> {
    const auto found{overlays_.find(normalized)};
    if (found == overlays_.end()) { return stdx::none; }
    return *found->second;
}

auto overlay_loader::overlaid_paths() const -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> paths;
    paths.reserve(overlays_.size());
    for (const auto& [path, text] : overlays_) { paths.emplace_back(path); }
    return paths;
}

auto overlay_loader::load(const std::filesystem::path& path)
    -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    auto normalized{normalize(path)};
    if (!normalized) { return make_mod_err(normalized.error()); }
    if (const auto it{overlays_.find(*normalized)}; it != overlays_.end()) { return *it->second; }
    const auto& resolved{*normalized};

    if (!path_utils::exists(resolved)) {
        return make_mod_err(fmt::format("Path '{}' does not exist", resolved.string()),
                            error::PATH_DOES_NOT_EXIST);
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved, ec)) {
        return make_mod_err(fmt::format("Path '{}' is not a file", resolved.string()),
                            error::PATH_IS_NOT_FILE);
    }

    const std::ifstream file{resolved, std::ios::in};
    if (!file.is_open()) {
        return make_mod_err(fmt::format("Failed to open file at path: '{}'", resolved.string()),
                            error::FAILED_TO_OPEN_FILE);
    }
    std::ostringstream buf;
    buf << file.rdbuf();
    return buf.str();
}

// Overlay keys must match the same canonicalization disk reads use, so both agree on identity
auto overlay_loader::normalize(const std::filesystem::path& path)
    -> stdx::result<std::filesystem::path, error> {
    PROFILE_FUNCTION();
    {
        const std::scoped_lock guard{canonical_->lock};
        if (const auto known{canonical_->known.find(path)}; known != canonical_->known.end()) {
            return known->second;
        }
    }

    std::error_code ec;
    auto            canonical_path{std::filesystem::weakly_canonical(path, ec)};
    if (ec) { return stdx::err{error::NORMALIZATION_FAILED}; }
    const std::scoped_lock guard{canonical_->lock};
    canonical_->known.try_emplace(path, canonical_path);
    return canonical_path;
}

auto overlay_loader::stamp_of(const std::filesystem::path& path) -> stdx::option<file_stamp> {
    PROFILE_FUNCTION();
    const auto normalized{normalize(path)};
    if (!normalized || overlays_.contains(*normalized)) { return stdx::none; }

    std::error_code ec;
    const auto      written{std::filesystem::last_write_time(*normalized, ec)};
    if (ec) { return stdx::none; }
    const auto size{std::filesystem::file_size(*normalized, ec)};
    if (ec) { return stdx::none; }
    return file_stamp{.written = written, .size = size};
}

auto overlay_loader::holds(const std::filesystem::path& path) -> bool {
    return overlays_.contains(path) || path_utils::is_file(path);
}

} // namespace ghoti::mod
