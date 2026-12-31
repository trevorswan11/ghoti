#include "driver/cmd/package_settings.hh"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <ostream>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "codegen/foreign_input.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "driver/package/script.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "target/triple.hh"

namespace ghoti::cmd::packages {

namespace {

// What a manifest or a script that names no C runtime reads as
constexpr std::string_view UNSAID_RUNTIME{"detect"};

// The one ghoti file that `raw` starts from, none for a build of other files alone
[[nodiscard]] auto source_of(const build::raw_options& raw) -> stdx::option<std::filesystem::path> {
    const auto is_source{[](const std::string& input) {
        return codegen::input_kind_of(input) == codegen::input_kind::GHOTI &&
               path_utils::is_file(input);
    }};
    if (!raw.input.empty()) {
        if (!is_source(raw.input)) { return stdx::none; }
        return std::filesystem::path{raw.input};
    }
    const auto found{std::ranges::find_if(raw.inputs, is_source)};
    if (found == raw.inputs.end()) { return stdx::none; }
    return std::filesystem::path{*found};
}

[[nodiscard]] auto same_file(const std::filesystem::path& a, const std::filesystem::path& b)
    -> bool {
    std::error_code ec;
    return std::filesystem::equivalent(a, b, ec) && !ec;
}

} // namespace

auto add_settings(build::raw_options&                    raw,
                  const package::graph&                  packages,
                  stdx::option<const package::artifact&> artifact,
                  bool                                   is_built) -> void {
    raw.packages         = packages.scopes();
    raw.enabled_features = packages.root().features;
    raw.declared_features.emplace();
    for (const auto& each : packages.root().declared.features) {
        raw.declared_features->emplace_back(each.name);
    }

    // Clang goes by the last define or flag it is given, so what the command line says goes last
    auto defines{std::exchange(raw.c_headers.defines, {})};
    auto c_flags{std::exchange(raw.c_headers.flags, {})};

    // What a library a package imports needs to be read and linked, the artifact needs too
    const auto take{[&](const package::artifact& from) {
        auto& c{raw.c_headers};
        c.include_dirs.insert(
            c.include_dirs.end(), from.include_dirs.begin(), from.include_dirs.end());
        c.defines.insert(c.defines.end(), from.defines.begin(), from.defines.end());
        c.flags.insert(c.flags.end(), from.c_flags.begin(), from.c_flags.end());
        raw.libraries.insert(raw.libraries.end(), from.libraries.begin(), from.libraries.end());
        for (const auto& dir : from.search_dirs) { raw.library_paths.emplace_back(dir.string()); }
        const bool own{is_built && &from == artifact.get()};
        auto&      inputs{own ? raw.extra_objects : raw.package_inputs};
        for (const auto& input : from.inputs) { inputs.emplace_back(input.string()); }
        for (const auto& source : from.c_sources) {
            raw.extra_objects.emplace_back(source.string());
        }
    }};
    if (artifact) { take(*artifact); }
    for (const auto& each : packages.packages | std::views::drop(1)) {
        take(*each.declared.library(packages.target));
    }
    // The flags win, then the artifact's settings, then the first a script or library gives
    if (raw.c_runtime.empty()) {
        // One that leaves it out says `detect`, which is up to the next then
        const auto settle{[&](const std::string& said) {
            const bool unsettled{raw.c_runtime.empty() || raw.c_runtime == UNSAID_RUNTIME};
            if (unsettled) { raw.c_runtime = said; }
        }};
        if (artifact) { settle(artifact->c_runtime); }
        for (const auto& each : packages.packages) {
            settle(each.scripted.c_runtime);
            if (&each == &packages.packages.front()) { continue; }
            settle(each.declared.library(packages.target)->c_runtime);
        }
    }
    if (raw.stack_size == 0 && artifact && artifact->stack_size) {
        raw.stack_size = *artifact->stack_size;
    }
    if (raw.mingw_dir.empty()) {
        if (artifact) { raw.mingw_dir = artifact->mingw_dir.string(); }
        for (const auto& each : packages.packages) {
            if (!raw.mingw_dir.empty()) { break; }
            raw.mingw_dir = each.scripted.mingw_dir.string();
            if (raw.mingw_dir.empty() && &each != &packages.packages.front()) {
                raw.mingw_dir = each.declared.library(packages.target)->mingw_dir.string();
            }
        }
    }
    if (raw.libc_dir.empty()) {
        if (artifact) { raw.libc_dir = artifact->libc_dir.string(); }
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
        for (const auto& input : found.inputs) { raw.package_inputs.emplace_back(input.string()); }
        for (const auto& source : found.c_sources) {
            raw.extra_objects.emplace_back(source.string());
        }
    }
    auto& c{raw.c_headers};
    // Clang's own flags go after every define, so one of a manifest's would win over `-D`
    if (!c.flags.empty()) {
        for (const auto& name : defines) { c.flags.emplace_back(fmt::format("-D{}", name)); }
        for (const auto& name : c.undefines) { c.flags.emplace_back(fmt::format("-U{}", name)); }
    }
    std::ranges::move(defines, std::back_inserter(c.defines));
    std::ranges::move(c_flags, std::back_inserter(c.flags));
}

auto check_request(const build::raw_options& raw,
                   codegen::output_type      type,
                   std::ostream&             error_stream) -> stdx::result<void, clap::error> {
    // What is only worth a warning is said by the build itself
    std::ostringstream said;
    if (const auto checked{build::options::process_raw(raw, type, said)}; !checked) {
        error_stream << said.str();
        return stdx::err{checked.error()};
    }
    std::vector<std::filesystem::path> named;
    for (const std::string_view module : raw.module_raw_args) {
        named.emplace_back(module.substr(module.find(',') + 1));
    }
    for (const auto* inputs :
         {&raw.inputs, &raw.extra_objects, &raw.assembly_inputs, &raw.ir_inputs}) {
        named.insert(named.end(), inputs->begin(), inputs->end());
    }
    for (const auto& path : named) {
        if (path_utils::exists(path)) { continue; }
        return clap::fatal(error_stream,
                           fmt::format("'{}' not found", path.string()),
                           clap::error::FILE_NOT_FOUND);
    }
    return {};
}

auto in_package(build::raw_options raw, codegen::output_type type, std::ostream& error_stream)
    -> stdx::result<build::raw_options, clap::error> {
    PROFILE_FUNCTION();
    const auto source{source_of(raw)};
    if (!source) { return raw; }
    std::error_code ec;
    const auto      file{std::filesystem::absolute(*source, ec)};
    const auto      found{package::find_manifest(file.parent_path())};
    // The manifest and a build script are read before there is a package to be in
    if (!found || same_file(file, *found)) { return raw; }
    const auto manifest{TRY(package::load(*found, error_stream))};
    if (manifest.build_script && same_file(file, manifest.build_script->root)) { return raw; }

    TRY(check_request(raw, type, error_stream));
    const auto target{target::target_facts::resolve(
        raw.target.empty() ? stdx::none : stdx::option<std::string_view>{raw.target})};
    const auto cache_dir{file_cache::local_dir(
        manifest.root,
        raw.cache_dir.empty() ? stdx::none : stdx::option<std::filesystem::path>{raw.cache_dir})};
    const auto packages{TRY(package::resolve_with_scripts(
        manifest,
        {.features         = raw.enabled_features,
         .default_features = !raw.no_default_features,
         .target           = target,
         .script_features  = {}},
        {.triple = raw.target, .profile = "debug", .cache_dir = cache_dir, .run = raw.runs_scripts},
        error_stream))};
    for (const auto& each : packages.packages) {
        if (!each.is_unanswered) { continue; }
        clap::warning(error_stream,
                      fmt::format("The build script of package '{}' has not run for this, so what "
                                  "it generates and turns on is missing; '--run-scripts' runs it",
                                  each.declared.name));
    }

    // What the file is the root of says how it is linked, else what the package is known by does
    const auto& artifacts{packages.root().declared.artifacts};
    const auto  own{std::ranges::find_if(artifacts, [&](const package::artifact& each) {
        return each.when.holds(target) && same_file(each.root, file);
    })};
    add_settings(raw,
                 packages,
                 own != artifacts.end() ? stdx::option<const package::artifact&>{*own}
                                        : packages.root().declared.main_artifact(target),
                 false);
    // A module the command line names is that one, whatever the package means by the name
    std::erase_if(raw.packages.front().imports, [&](const auto& import) {
        return std::ranges::any_of(raw.module_raw_args, [&](std::string_view module) {
            return module.substr(0, module.find(',')) == import.first;
        });
    });
    if (raw.comptime_seed.empty() && manifest.comptime_seed) {
        raw.comptime_seed = std::to_string(*manifest.comptime_seed);
    }
    return raw;
}

} // namespace ghoti::cmd::packages
