#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>
#include <utility>

#include <fmt/format.h>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/package.hh"
#include "driver/package/edit.hh"
#include "driver/package/manifest.hh"
#include "module/module.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"

namespace ghoti::cmd {

auto add_cmd::execute() -> stdx::result<void, clap::error> {
    const auto      refuse{[&](std::string message) {
        return clap::fatal(error_stream_, std::move(message), clap::error::INVALID_MANIFEST);
    }};
    std::error_code ec;
    const auto      from{opts_.from.empty() ? std::filesystem::current_path(ec)
                                            : std::filesystem::path{opts_.from}};
    const auto      found{package::find_manifest(from)};
    if (!found) {
        return clap::fatal(
            error_stream_,
            fmt::format("No '{}' here or in a folder above to add to", file_cache::MANIFEST_NAME),
            clap::error::FILE_NOT_FOUND);
    }
    const auto manifest{TRY(package::load(*found, error_stream_))};

    // The folder is named from where the command is run, and written from the package's folder
    const auto folder{std::filesystem::absolute(from / opts_.path, ec).lexically_normal()};
    const auto theirs{folder / file_cache::MANIFEST_NAME};
    if (!path_utils::is_file(theirs)) {
        return refuse(fmt::format(
            "No package at '{}': there is no '{}' in it", opts_.path, file_cache::MANIFEST_NAME));
    }
    const auto added{TRY(package::load(theirs, error_stream_))};
    if (!added.library()) {
        return refuse(fmt::format("Package '{}' has no library to import", added.name));
    }
    const auto name{opts_.name.empty() ? added.name : opts_.name};
    if (!package::is_name(name)) {
        return refuse(fmt::format("'{}' can't name a dependency: a name is letters, digits, '_' "
                                  "and '-'",
                                  name));
    }
    if (name == mod::PACKAGE_IMPORT) {
        return refuse(
            fmt::format("'import {0};' is the package itself, so a dependency can't be named '{0}'",
                        mod::PACKAGE_IMPORT));
    }
    if (manifest.find_dependency(name)) {
        return refuse(
            fmt::format("Package '{}' already has a dependency named '{}'", manifest.name, name));
    }

    auto written{folder.lexically_relative(manifest.root).generic_string()};
    if (written.empty()) { written = folder.generic_string(); }
    const auto before{path_utils::read_file(manifest.path)};
    const auto after{package::with_dependency(before, name, written)};
    if (!after) {
        return refuse(fmt::format(
            "'{}' could not be edited: {}", manifest.path.generic_string(), after.error()));
    }

    const auto write{[&](const std::string& text) {
        std::ofstream out{manifest.path, std::ios::binary | std::ios::trunc};
        return static_cast<bool>(out << text);
    }};
    if (!write(*after)) {
        return clap::fatal(error_stream_,
                           fmt::format("Could not write '{}'", manifest.path.generic_string()),
                           clap::error::IO_ERROR);
    }
    // What was written is read back, and an edit that broke the manifest is undone
    if (!package::load(manifest.path, error_stream_)) {
        DISCARD(write(before));
        return refuse(fmt::format("'{}' was left as it was", manifest.path.generic_string()));
    }
    return {};
}

} // namespace ghoti::cmd
