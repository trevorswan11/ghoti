#include "driver/cmd/lsp/builtin_file.hh"

#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/env.hh"
#include "support/path_utils.hh"

namespace ghoti::lsp {

namespace {

// FNV-1a, so a source names the same file in every run
[[nodiscard]] auto digest_of(std::string_view bytes) noexcept -> u64 {
    u64 state{0xcbf29ce484222325ULL};
    for (const char c : bytes) {
        state ^= static_cast<u8>(c);
        state *= 0x100000001b3ULL;
    }
    return state;
}

// Removes a file this module made read-only, if it's there
auto remove_read_only(const std::filesystem::path& path) -> void {
    std::error_code ec;
    std::filesystem::permissions(
        path, std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ec);
    std::filesystem::remove(path, ec);
}

} // namespace

auto builtin_module_file(std::string_view source) -> stdx::option<std::filesystem::path> {
    const auto cache{user_cache_dir()};
    if (!cache) { return stdx::none; }

    const auto      dir{*cache / "lsp"};
    const auto      path{dir / fmt::format("builtin-{:016x}.gh", digest_of(source))};
    std::error_code ec;
    if (path_utils::is_file(path) && std::filesystem::file_size(path, ec) == source.size() && !ec) {
        return path;
    }

    // Written beside its final name and moved there, so a reader never sees half of it
    std::filesystem::create_directories(dir, ec);
    const auto partial{dir / fmt::format("{}.partial", path.filename().string())};
    remove_read_only(partial);
    {
        std::ofstream out{partial, std::ios::binary | std::ios::trunc};
        if (!out) { return stdx::none; }
        out.write(source.data(), static_cast<std::streamsize>(source.size()));
        if (!out) { return stdx::none; }
    }
    std::filesystem::permissions(partial,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::others_read,
                                 ec);
    remove_read_only(path);
    std::filesystem::rename(partial, path, ec);
    if (ec && !path_utils::is_file(path)) { return stdx::none; }
    return path;
}

} // namespace ghoti::lsp
