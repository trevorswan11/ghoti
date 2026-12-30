#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/package/manifest.hh"
#include "module/module.hh"
#include "target/triple.hh"

namespace ghoti::package {

// One package of a build, with what the build turned on in it
struct node {
    manifest declared;
    // The features that are on, in order
    std::vector<std::string> features{};
    // Each dependency in the build, by the name it is imported as and its place in the graph
    std::vector<std::pair<std::string, usize>> imports{};
    // What its build script answered with, nothing for a package without one
    script_output scripted{};
    // Whether it has a script that never ran as this build would run it, and wasn't run for it
    bool is_unanswered{false};
};

// A feature a package's build script turned on, by the package's manifest
struct script_feature {
    std::filesystem::path manifest;
    std::string           name;
};

// The package being built and every package it reaches, the one being built first
struct graph {
    std::vector<node> packages;
    // The target the graph was resolved for, which picks the library each dependency gives
    target::target_facts target{};

    [[nodiscard]] auto root() const -> const node& { return packages.front(); }

    // What the compiler resolves each module's imports and features through
    [[nodiscard]] auto scopes() const -> std::vector<mod::package_scope>;
};

struct resolve_options {
    // The features asked for on the command line, and whether the root's defaults are on too
    gsl::span<const std::string> features{};
    bool                         default_features{true};
    // What a `when` is checked against
    target::target_facts target{};
    // What build scripts turned on, each on once its package is part of the build
    gsl::span<const script_feature> script_features{};
};

// Loads what `root` depends on for this target and settles features, reporting to `error_stream`
[[nodiscard]] auto resolve(manifest               root,
                           const resolve_options& options,
                           std::ostream&          error_stream) -> stdx::result<graph, clap::error>;

} // namespace ghoti::package
