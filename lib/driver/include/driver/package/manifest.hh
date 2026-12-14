#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/sema/context.hh"
#include "driver/clap/error.hh"
#include "driver/package/semver.hh"

namespace ghoti::package {

enum class artifact_kind : u8 {
    EXE,
    STATIC_LIB,
    DYNAMIC_LIB,
    OBJECT,
    TESTS,
};

// Something a package builds, its paths already made absolute from the package's folder
struct artifact {
    std::string                        name;
    artifact_kind                      kind{artifact_kind::EXE};
    std::filesystem::path              root;
    std::vector<std::string>           include_dirs{};
    std::vector<std::string>           defines{};
    std::vector<std::string>           libraries{};
    std::vector<std::filesystem::path> search_dirs{};
    std::vector<std::filesystem::path> inputs{};
    bool                               emit_h{false};
    // The features that have to be on for it to be built
    std::vector<std::string> required_features{};
};

// A switch code reads as `@cfg(feature.<name>)`, and the features it turns on with it
struct feature {
    std::string              name;
    std::vector<std::string> enables{};
};

// A profile with what it inherits already folded in
struct profile {
    std::string         name;
    sema::optimize_mode mode{sema::optimize_mode::DEBUG};
    bool                strip{false};
};

// A package as its `ghoti.gh` declares it
struct manifest {
    // The manifest file and the folder it sits in
    std::filesystem::path    path;
    std::filesystem::path    root;
    std::string              name;
    package::version         version;
    std::string              description{};
    std::string              license{};
    std::vector<feature>     features{};
    std::vector<std::string> default_features{};
    std::vector<artifact>    artifacts{};
    // `debug` and `release` first, as declared or as they are when nothing declares them
    std::vector<profile> profiles{};

    [[nodiscard]] auto find_artifact(std::string_view named) const -> stdx::option<const artifact&>;
    [[nodiscard]] auto find_profile(std::string_view named) const -> stdx::option<const profile&>;
    [[nodiscard]] auto find_feature(std::string_view named) const -> stdx::option<const feature&>;

    // Every feature that is on once `asked` are, each with what it enables. An unknown name fails
    // with that name
    [[nodiscard]] auto enabled_features(gsl::span<const std::string> asked, bool defaults) const
        -> stdx::result<std::vector<std::string>, std::string>;
};

// Whether `name` can name a package, an artifact or a profile: letters, digits, `_` and `-`
[[nodiscard]] auto is_name(std::string_view name) -> bool;

// The nearest `ghoti.gh` in `folder` or a folder above it
[[nodiscard]] auto find_manifest(const std::filesystem::path& folder)
    -> stdx::option<std::filesystem::path>;

// Reads the manifest at `path`, reporting what is wrong with it to `error_stream`
[[nodiscard]] auto load(const std::filesystem::path& path, std::ostream& error_stream)
    -> stdx::result<manifest, clap::error>;

} // namespace ghoti::package
