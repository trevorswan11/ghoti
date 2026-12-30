#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>

#include <stdx/result.hh>

#include "driver/clap/error.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"

namespace ghoti::package {

// The module a build script imports as `script`, which ships beside `build`
constexpr std::string_view SCRIPT_MODULE{"script"};

// How a build runs the scripts of the packages it reaches
struct script_options {
    // The target being built for, the host's when empty, and the profile's name
    std::string triple{};
    std::string profile{"debug"};
    // The cache folder of the project being built, which each script's output is kept under
    std::filesystem::path cache_dir;
    // Whether a script with no current output is run, or left out as an editor leaves it.
    //
    // It runs with all that whoever builds may do, so only a command that builds asks for it
    bool run{true};
};

// Resolves the packages `root` reaches and runs each one's script, whose features join the graph
[[nodiscard]] auto resolve_with_scripts(const manifest&       root,
                                        resolve_options       options,
                                        const script_options& scripts,
                                        std::ostream&         error_stream)
    -> stdx::result<graph, clap::error>;

} // namespace ghoti::package
