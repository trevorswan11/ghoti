#pragma once

#include <ostream>

#include <stdx/option.hh>
#include <stdx/result.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"

namespace ghoti::cmd::packages {

// Gives `raw` what the packages need to be read and linked, `artifact` first where it `is_built`
auto add_settings(build::raw_options&                    raw,
                  const package::graph&                  packages,
                  stdx::option<const package::artifact&> artifact,
                  bool                                   is_built) -> void;

// Refuses what no build of `raw` as a `type` could accept, whatever its package adds to it
[[nodiscard]] auto check_request(const build::raw_options& raw,
                                 codegen::output_type      type,
                                 std::ostream& error_stream) -> stdx::result<void, clap::error>;

// `raw` for `type`, retaining everything its source file's package exposes without modification.
//
// No script runs until the request itself is validated.
[[nodiscard]] auto
in_package(build::raw_options raw, codegen::output_type type, std::ostream& error_stream)
    -> stdx::result<build::raw_options, clap::error>;

} // namespace ghoti::cmd::packages
