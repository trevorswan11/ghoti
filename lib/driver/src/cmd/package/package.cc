#include "driver/cmd/package.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/build/run.hh"
#include "driver/cmd/build/test.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "driver/package/script.hh"
#include "sema/context.hh"
#include "support/file_cache.hh"
#include "target/triple.hh"

namespace ghoti::cmd {

namespace {

using package::artifact_kind;

[[nodiscard]] auto mode_name(sema::optimize_mode mode) -> std::string_view {
    switch (mode) {
    case sema::optimize_mode::RELEASE_SAFE:  return "release_safe";
    case sema::optimize_mode::RELEASE_FAST:  return "release_fast";
    case sema::optimize_mode::RELEASE_SMALL: return "release_small";
    default:                                 return "debug";
    }
}

[[nodiscard]] auto output_type_of(artifact_kind kind) -> codegen::output_type {
    switch (kind) {
    case artifact_kind::STATIC_LIB:  return codegen::output_type::STATIC_LIBRARY;
    case artifact_kind::DYNAMIC_LIB: return codegen::output_type::DYNAMIC_LIBRARY;
    case artifact_kind::OBJECT:      return codegen::output_type::OBJECT;
    default:                         return codegen::output_type::EXECUTABLE;
    }
}

} // namespace

auto package_cmd::chosen(const package::node& built, const target::target_facts& target) const
    -> stdx::result<std::vector<package::artifact>, clap::error> {
    using packages::action;
    const auto& manifest{built.declared};
    const auto& features{built.features};
    const auto  refuse{[&](std::string message) {
        return clap::fatal(error_stream_, std::move(message), clap::error::INVALID_MANIFEST);
    }};
    // The first feature `artifact` needs that isn't on
    const auto lacking{[&](const package::artifact& artifact) -> stdx::option<std::string_view> {
        for (const auto& needed : artifact.required_features) {
            if (!std::ranges::contains(features, needed)) { return std::string_view{needed}; }
        }
        return stdx::none;
    }};
    const auto names_of{[&](auto&& keep) {
        std::vector<std::string_view> names;
        for (const auto& each : manifest.artifacts) {
            // Artifacts for different targets may share a name, which is listed once
            if (keep(each) && !std::ranges::contains(names, each.name)) {
                names.emplace_back(each.name);
            }
        }
        return names;
    }};

    // Artifacts that share a name are one per target, so a target may build only one of them
    for (auto at{manifest.artifacts.begin()}; at != manifest.artifacts.end(); ++at) {
        if (!at->when.holds(target)) { continue; }
        const auto again{
            std::ranges::find_if(std::next(at), manifest.artifacts.end(), [&](const auto& each) {
                return each.name == at->name && each.when.holds(target);
            })};
        if (again != manifest.artifacts.end()) {
            return refuse(fmt::format(
                "Package '{}' has more than one artifact named '{}' for this target; their "
                "'when' conditions have to leave one for each target",
                manifest.name,
                at->name));
        }
    }

    if (!opts_.artifact.empty()) {
        if (!manifest.find_artifact(opts_.artifact)) {
            return refuse(fmt::format("Package '{}' has no artifact named '{}'; it has {}",
                                      manifest.name,
                                      opts_.artifact,
                                      fmt::join(names_of([](const auto&) { return true; }), ", ")));
        }
        const auto named{manifest.find_artifact(opts_.artifact, target)};
        if (!named) {
            return refuse(fmt::format("'{}' is not built for this target", opts_.artifact));
        }
        if (opts_.what == action::BUILD && named->kind == artifact_kind::TESTS) {
            return refuse(fmt::format(
                "'{}' is a tests artifact, which 'ghoti test {}' runs", named->name, named->name));
        }
        if (opts_.what == action::RUN && named->kind != artifact_kind::EXE) {
            return refuse(
                fmt::format("'{}' is not an executable, so there is nothing to run", named->name));
        }
        if (opts_.what == action::TEST && named->kind == artifact_kind::OBJECT) {
            return refuse(fmt::format("'{}' is an object, which has no tests to run", named->name));
        }
        if (const auto feature{lacking(*named)}) {
            return refuse(fmt::format("'{}' needs the feature '{}', which '--feature {}' turns on",
                                      named->name,
                                      *feature,
                                      *feature));
        }
        return std::vector{*named};
    }

    std::vector<package::artifact> picked;
    for (const auto& each : manifest.artifacts) {
        const bool wanted{opts_.what == action::BUILD ? each.kind != artifact_kind::TESTS
                          : opts_.what == action::RUN ? each.kind == artifact_kind::EXE
                                                      : each.kind != artifact_kind::OBJECT};
        // Two artifacts with one root have the same tests, which run once
        const bool repeated{opts_.what == action::TEST &&
                            std::ranges::contains(picked, each.root, &package::artifact::root)};
        // An artifact for another target, or whose features are off, is no part of this build
        if (wanted && !repeated && each.when.holds(target) && !lacking(each)) {
            picked.emplace_back(each);
        }
    }
    if (opts_.what == action::RUN && picked.size() != 1) {
        const auto names{names_of([](const auto& a) { return a.kind == artifact_kind::EXE; })};
        return refuse(picked.empty()
                          ? fmt::format("Package '{}' has no executable to run", manifest.name)
                          : fmt::format("Package '{}' has several executables; name one of {}",
                                        manifest.name,
                                        fmt::join(names, ", ")));
    }
    if (picked.empty()) {
        return refuse(fmt::format("Package '{}' has nothing to {}",
                                  manifest.name,
                                  opts_.what == action::TEST ? "test" : "build"));
    }
    return picked;
}

auto package_cmd::flags_for(const package::graph&    packages,
                            const package::artifact& artifact,
                            const package::profile&  profile) const -> build::raw_options {
    const auto& manifest{packages.root().declared};
    auto        raw{opts_.shared};
    raw.packages         = packages.scopes();
    raw.enabled_features = packages.root().features;
    raw.declared_features.emplace();
    for (const auto& each : manifest.features) { raw.declared_features->emplace_back(each.name); }
    raw.input = artifact.root.string();
    raw.mode  = mode_name(profile.mode);
    raw.strip = profile.strip;
    raw.lto   = profile.lto;
    if (profile.debug_info) {
        raw.debug_info    = *profile.debug_info;
        raw.no_debug_info = !*profile.debug_info;
    }
    raw.dynamic = artifact.kind == artifact_kind::DYNAMIC_LIB;
    // What a library a package imports needs to be read and linked, the artifact needs too
    const auto take{[&](const package::artifact& from) {
        auto& c{raw.c_headers};
        c.include_dirs.insert(
            c.include_dirs.end(), from.include_dirs.begin(), from.include_dirs.end());
        c.defines.insert(c.defines.end(), from.defines.begin(), from.defines.end());
        c.flags.insert(c.flags.end(), from.c_flags.begin(), from.c_flags.end());
        raw.libraries.insert(raw.libraries.end(), from.libraries.begin(), from.libraries.end());
        for (const auto& dir : from.search_dirs) { raw.library_paths.emplace_back(dir.string()); }
        for (const auto& input : from.inputs) { raw.extra_objects.emplace_back(input.string()); }
        for (const auto& source : from.c_sources) {
            raw.extra_objects.emplace_back(source.string());
        }
    }};
    take(artifact);
    for (const auto& each : packages.packages | std::views::drop(1)) {
        take(*each.declared.library(packages.target));
    }
    // The flags win, then the artifact's settings, then the first a script or library gives
    if (raw.c_runtime == "detect") {
        raw.c_runtime = artifact.c_runtime;
        for (const auto& each : packages.packages) {
            if (raw.c_runtime != "detect") { break; }
            raw.c_runtime = each.scripted.c_runtime;
            if (raw.c_runtime == "detect" && &each != &packages.packages.front()) {
                raw.c_runtime = each.declared.library(packages.target)->c_runtime;
            }
        }
    }
    if (raw.stack_size == 0 && artifact.stack_size) { raw.stack_size = *artifact.stack_size; }
    if (raw.mingw_dir.empty()) {
        raw.mingw_dir = artifact.mingw_dir.string();
        for (const auto& each : packages.packages) {
            if (!raw.mingw_dir.empty()) { break; }
            raw.mingw_dir = each.scripted.mingw_dir.string();
            if (raw.mingw_dir.empty() && &each != &packages.packages.front()) {
                raw.mingw_dir = each.declared.library(packages.target)->mingw_dir.string();
            }
        }
    }
    if (raw.libc_dir.empty()) {
        raw.libc_dir = artifact.libc_dir.string();
        for (const auto& each : packages.packages) {
            if (!raw.libc_dir.empty()) { break; }
            raw.libc_dir = each.scripted.libc_dir.string();
            if (raw.libc_dir.empty() && &each != &packages.packages.front()) {
                raw.libc_dir = each.declared.library(packages.target)->libc_dir.string();
            }
        }
    }
    // What a package's script found is needed wherever the package's code ends up
    for (const auto& each : packages.packages) {
        const auto& found{each.scripted};
        auto&       c{raw.c_headers};
        c.include_dirs.insert(
            c.include_dirs.end(), found.include_dirs.begin(), found.include_dirs.end());
        c.defines.insert(c.defines.end(), found.defines.begin(), found.defines.end());
        c.flags.insert(c.flags.end(), found.c_flags.begin(), found.c_flags.end());
        raw.libraries.insert(raw.libraries.end(), found.libraries.begin(), found.libraries.end());
        for (const auto& dir : found.search_dirs) { raw.library_paths.emplace_back(dir.string()); }
        for (const auto& input : found.inputs) { raw.extra_objects.emplace_back(input.string()); }
        for (const auto& source : found.c_sources) {
            raw.extra_objects.emplace_back(source.string());
        }
    }

    // A run or a test leaves nothing behind, so only a build has somewhere to write
    if (opts_.what != packages::action::BUILD) { return raw; }
    const auto out_dir{opts_.out_dir.empty()
                           ? manifest.root / build::DEFAULT_OUTPUT_DIR / profile.name
                           : std::filesystem::path{opts_.out_dir}};
    const auto extension{codegen::get_default_output_extension(
        output_type_of(artifact.kind),
        raw.target.empty() ? stdx::none : stdx::option<std::string_view>{raw.target})};
    raw.output = (out_dir / fmt::format("{}{}", artifact.name, extension)).string();

    // The artifact's own forms and the command line's are each written once, named for it
    using package::emit_kind;
    using form = std::pair<gsl::not_null<stdx::option<std::string>*>, std::string_view>;
    const std::array<form, 6> forms{{{&raw.emit_gir_path, ".gir"},
                                     {&raw.emit_uir_path, ".uir"},
                                     {&raw.emit_llvm_ir_path, ".ll"},
                                     {&raw.emit_llvm_bc_path, ".bc"},
                                     {&raw.emit_asm_path, ".s"},
                                     {&raw.emit_h_path, ".h"}}};
    auto                      wanted{artifact.emit};
    if (artifact.emit_h) { wanted.emplace_back(emit_kind::H); }
    wanted.insert(wanted.end(), opts_.emit.begin(), opts_.emit.end());
    for (const auto kind : wanted) {
        const auto& [path, ext]{forms.at(std::to_underlying(kind))};
        if (!*path) { *path = (out_dir / fmt::format("{}{}", artifact.name, ext)).string(); }
    }
    return raw;
}

auto package_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
    using packages::action;
    std::error_code ec;
    const auto      from{opts_.from.empty() ? std::filesystem::current_path(ec)
                                            : std::filesystem::path{opts_.from}};
    const auto      found{package::find_manifest(from)};
    if (!found) {
        return clap::fatal(error_stream_,
                           fmt::format("No '{}' here or in a folder", file_cache::MANIFEST_NAME),
                           clap::error::FILE_NOT_FOUND);
    }
    const auto manifest{TRY(package::load(*found, error_stream_))};

    const auto profile{manifest.find_profile(opts_.profile)};
    if (!profile) {
        std::vector<std::string_view> names;
        names.reserve(manifest.profiles.size());
        for (const auto& each : manifest.profiles) { names.emplace_back(each.name); }
        return clap::fatal(error_stream_,
                           fmt::format("Package '{}' has no profile named '{}'; it has {}",
                                       manifest.name,
                                       opts_.profile,
                                       fmt::join(names, ", ")),
                           clap::error::INVALID_MANIFEST);
    }

    const auto target{target::target_facts::resolve(
        opts_.shared.target.empty() ? stdx::none
                                    : stdx::option<std::string_view>{opts_.shared.target})};
    const auto cache_dir{
        file_cache::local_dir(manifest.root,
                              opts_.shared.cache_dir.empty()
                                  ? stdx::none
                                  : stdx::option<std::filesystem::path>{opts_.shared.cache_dir})};
    const auto packages{TRY(package::resolve_with_scripts(
        manifest,
        {.features         = opts_.shared.enabled_features,
         .default_features = !opts_.no_default_features,
         .target           = target,
         .script_features  = {}},
        {.triple = opts_.shared.target, .profile = profile->name, .cache_dir = cache_dir},
        error_stream_))};

    // One seed for every artifact, the flag's over the manifest's, drawn once for `random`
    auto seed{opts_.shared.comptime_seed};
    if (seed.empty() && manifest.comptime_seed) { seed = std::to_string(*manifest.comptime_seed); }
    if (seed == "random") {
        seed = std::to_string(TRY(build::comptime_seed_of(seed, error_stream_)));
    }

    for (const auto& artifact : TRY(chosen(packages.root(), target))) {
        auto raw{flags_for(packages, artifact, *profile)};
        raw.comptime_seed  = seed;
        raw.forwarded_args = opts_.program_args;
        auto built{TRY(build::options::process_raw(raw,
                                                   opts_.what == action::BUILD
                                                       ? output_type_of(artifact.kind)
                                                       : codegen::output_type::EXECUTABLE,
                                                   error_stream_))};

        if (opts_.what == action::RUN) {
            run_cmd run{std::move(built), error_stream_};
            TRY(run.execute());
        } else if (opts_.what == action::TEST) {
            test_cmd test{std::move(built), error_stream_};
            TRY(test.execute());
        } else if (artifact.kind == artifact_kind::EXE) {
            build_exe exe{std::move(built), error_stream_};
            TRY(exe.execute());
        } else if (artifact.kind == artifact_kind::OBJECT) {
            build_obj object{std::move(built), error_stream_};
            TRY(object.execute());
        } else {
            build_lib library{std::move(built), error_stream_};
            TRY(library.execute());
        }
    }
    return {};
}

} // namespace ghoti::cmd
