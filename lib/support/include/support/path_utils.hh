#pragma once

#include <filesystem>
#include <ios>
#include <string>
#include <string_view>

#include <stdx/option.hh>

namespace ghoti::path_utils {

// Create a relative version of the path if absolute
[[nodiscard]] auto make_relative(const std::filesystem::path& path)
    -> stdx::option<std::filesystem::path>;

// Parses a `file://` URI into a native filesystem path; none for any other scheme
[[nodiscard]] auto uri_to_path(std::string_view uri) -> stdx::option<std::filesystem::path>;

// Renders a filesystem path as a `file://` URI per the LSP spec's URI conventions
[[nodiscard]] auto path_to_uri(const std::filesystem::path& path) -> std::string;

// The path as UTF-8 for printing; `path.string()` goes through the Windows code page instead,
// which turns anything it can't hold into '?'
[[nodiscard]] auto display(const std::filesystem::path& path) -> std::string;

// Whether `path` is `dir` or under it by name: case insensitive (Windows) and neither is resolved
[[nodiscard]] auto is_within(const std::filesystem::path& path, const std::filesystem::path& dir)
    -> bool;

// The file that makes its folder a module, which `import name;` finds in `name`
inline constexpr std::string_view DIRECTORY_MODULE{"mod.gh"};

// What the module at `path` is called: its stem, or its folder's name for a `mod.gh`
[[nodiscard]] auto module_name(const std::filesystem::path& path) -> std::string;
// The file name to show for `path`, with the folder of a `mod.gh`
[[nodiscard]] auto module_file(const std::filesystem::path& path) -> std::string;

[[nodiscard]] auto exists(const std::filesystem::path& path) -> bool;
[[nodiscard]] auto is_file(const std::filesystem::path& path) -> bool;

[[nodiscard]] auto read_file(const std::filesystem::path& path,
                             std::ios::openmode           mode = std::ios::binary) -> std::string;

} // namespace ghoti::path_utils
