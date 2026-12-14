#pragma once

#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "compiler/module/module.hh"
#include "driver/clap/error.hh"
#include "driver/package/manifest.hh"

namespace ghoti::package {

// One package of a build, with what the build turned on in it
struct node {
    manifest declared;
    // The features that are on, in order
    std::vector<std::string> features{};
    // Each dependency that is part of the build, by the name it is imported as and where it is in
    // the graph
    std::vector<std::pair<std::string, usize>> imports{};
};

// The package being built and every package it reaches, the one being built first
struct graph {
    std::vector<node> packages;

    [[nodiscard]] auto root() const -> const node& { return packages.front(); }

    // What the compiler resolves each module's imports and features through
    [[nodiscard]] auto scopes() const -> std::vector<mod::package_scope>;
};

struct resolve_options {
    // The features asked for on the command line, and whether the root's defaults are on too
    gsl::span<const std::string> features{};
    bool                         default_features{true};
    // What a `when` is checked against
    codegen::target_facts target{};
};

// Loads every package `root` depends on for this target and settles each one's features.
// What can't be settled is reported to `error_stream`
[[nodiscard]] auto resolve(manifest               root,
                           const resolve_options& options,
                           std::ostream&          error_stream) -> stdx::result<graph, clap::error>;

} // namespace ghoti::package
