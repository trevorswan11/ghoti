#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fmt/format.h>
#include <stdx/result.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/package.hh"
#include "driver/package/manifest.hh"
#include "driver/package/semver.hh"
#include "ghoti/config.h"
#include "support/file_cache.hh"
#include "support/path_utils.hh"

namespace ghoti::cmd {

namespace {

constexpr std::string_view PROGRAM{R"(pub const main = fn(): i32 {
    return 0;
};

test "it starts" {
    @assert(main() == 0);
}
)"};

constexpr std::string_view LIBRARY{R"(/// The sum of two numbers
pub const add = fn(a: i32, b: i32): i32 {
    return a + b;
};

test "add" {
    @assert(add(2, 3) == 5);
}
)"};

// The manifest of a package that builds one artifact from `root`
[[nodiscard]] auto manifest_text(std::string_view name, bool library, std::string_view root)
    -> std::string {
    // A package made by this compiler builds with it and every later one
    const auto running{package::version::parse(GHOTI_VERSION_STR)};
    const auto needs{running ? fmt::format(">={}", running->release().to_string())
                             : std::string{">=0.0.0"}};
    return fmt::format(R"(import build;

pub const package: build.Package = .{{
    .name = "{}",
    .version = "0.1.0",
    .ghoti = "{}",
    .artifacts = &.{{
        .{{ .name = "{}", .kind = {}, .root = "{}" }},
    }},
}};
)",
                       name,
                       needs,
                       name,
                       library ? ".static_lib" : ".exe",
                       root);
}

[[nodiscard]] auto write(const std::filesystem::path& path, std::string_view text) -> bool {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out{path, std::ios::binary};
    return static_cast<bool>(out << text);
}

} // namespace

auto new_cmd::execute() -> stdx::result<void, clap::error> {
    if (!package::is_name(opts_.name)) {
        return clap::fatal_error(
            error_stream_,
            fmt::format("'{}' can't name a package: a name is letters, digits, '_' and '-'",
                        opts_.name),
            clap::error::INVALID_MANIFEST);
    }

    std::error_code ec;
    const auto      folder{std::filesystem::absolute(opts_.folder.empty()
                                                         ? std::filesystem::path{opts_.name}
                                                         : std::filesystem::path{opts_.folder},
                                                     ec)};
    const auto      manifest{folder / file_cache::MANIFEST_NAME};
    if (path_utils::exists(manifest)) {
        return clap::fatal_error(
            error_stream_,
            fmt::format("'{}' already holds a package", folder.generic_string()),
            clap::error::CONFLICTING_OPTIONS);
    }

    const std::string_view root{opts_.library ? "src/lib.gh" : "src/main.gh"};
    const bool written{write(manifest, manifest_text(opts_.name, opts_.library, root)) &&
                       // A source file already there is the package's, and is left as it is
                       (path_utils::exists(folder / root) ||
                        write(folder / root, opts_.library ? LIBRARY : PROGRAM)) &&
                       (path_utils::exists(folder / ".gitignore") ||
                        write(folder / ".gitignore", "ghoti-out/\n.ghoti-cache/\n"))};
    if (!written) {
        return clap::fatal_error(
            error_stream_,
            fmt::format("Could not write the package to '{}'", folder.generic_string()),
            clap::error::IO_ERROR);
    }
    return {};
}

} // namespace ghoti::cmd
