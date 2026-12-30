#include "driver/package/manifest.hh"

#include "ast/primitive.hh"
#include "codegen/target.hh"
#include "data_file.hh"
#include "target/triple.hh"

#include <algorithm>
#include <filesystem>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/package/semver.hh"
#include "ghoti/config.h"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "types/type.hh"

namespace ghoti::package {

namespace {

constexpr data_kind PACKAGE{.name    = "package",
                            .type    = "build.Package",
                            .file    = "A manifest",
                            .subject = "The package",
                            .failure = clap::error::INVALID_MANIFEST};

// Turns the evaluated `package` into a manifest, noting what the schema's types can't rule out
class decoder {
  public:
    decoder(manifest& out, std::vector<problem>& problems) : out_{out}, problems_{problems} {}

    auto decode(const value& package) -> void {
        out_.name = text_of(package, "name");
        if (!is_name(out_.name)) {
            report(where("name"), "A package's name is letters, digits, '_' and '-'");
        }
        if (const auto parsed{version::parse(text_of(package, "version"))}) {
            out_.version = *parsed;
        } else {
            report(where("version"),
                   fmt::format("'{}' is not a version, which is written as '1.4.0'",
                               text_of(package, "version")));
        }
        out_.description = optional_text(package, "description");
        out_.license     = optional_text(package, "license");

        decode_dependencies(package);
        decode_features(package);
        const auto artifacts{package.field("artifacts")};
        usize      index{0};
        for (const auto& each : artifacts ? artifacts->items() : std::vector<value>{}) {
            decode_artifact(each, index++);
        }
        decode_profiles(package.field("profiles"));
        if (const auto seed{package.field("comptime_seed")}) {
            if (const auto held{seed->some()}) { out_.comptime_seed = held->number(); }
        }

        const auto declared{package.field("script")};
        if (const auto held{declared ? declared->some() : stdx::none}) {
            script written{.root = rooted(held->text_of("root"))};
            for (const auto& each : held->texts_of("inputs")) {
                written.inputs.emplace_back(rooted(each));
            }
            written.env = held->texts_of("env");
            out_.build_script.emplace(std::move(written));
        }
    }

  private:
    // What one declared profile sets, before anything is inherited
    struct declared_profile {
        std::string                       name;
        std::string                       inherits;
        stdx::option<sema::optimize_mode> mode;
        stdx::option<bool>                strip;
        stdx::option<bool>                lto;
        stdx::option<bool>                debug_info;
        usize                             index{0};
    };

  private:
    auto report(steps at, std::string message) -> void {
        problems_.emplace_back(sema::error::INVALID_MANIFEST, std::move(message), std::move(at));
    }

    [[nodiscard]] static auto text_of(const value& in, std::string_view name) -> std::string {
        const auto field{in.field(name)};
        return field ? field->text() : std::string{};
    }

    [[nodiscard]] static auto optional_text(const value& in, std::string_view name) -> std::string {
        const auto field{in.field(name)};
        const auto held{field ? field->some() : stdx::none};
        return held ? held->text() : std::string{};
    }

    [[nodiscard]] static auto texts_of(const stdx::option<value>& in, std::string_view name)
        -> std::vector<std::string> {
        std::vector<std::string> out;
        const auto               field{in ? in->field(name) : stdx::none};
        for (const auto& each : field ? field->items() : std::vector<value>{}) {
            out.emplace_back(each.text());
        }
        return out;
    }

    // A path the manifest writes from the package's folder
    [[nodiscard]] auto rooted(const std::string& written) const -> std::filesystem::path {
        const std::filesystem::path path{written};
        return (path.is_absolute() ? path : out_.root / path).lexically_normal();
    }

    auto decode_artifact(const value& in, usize index) -> void {
        artifact built{.name = text_of(in, "name"), .root = {}};
        built.when = condition_of(in.field("when"));
        // One name may stand for an artifact per target, each saying with `when` which it is for
        const auto conditional{
            [](const artifact& each) { return each.when.what != condition::kind::ALWAYS; }};
        const auto taken{std::ranges::find(out_.artifacts, built.name, &artifact::name)};
        if (!is_name(built.name)) {
            report(where("artifacts", index, "name"),
                   "An artifact's name is letters, digits, '_' and '-'");
        } else if (taken != out_.artifacts.end() && (!conditional(*taken) || !conditional(built))) {
            report(where("artifacts", index, "name"),
                   fmt::format("The package already has an artifact named '{}'; artifacts share "
                               "a name only when each says with 'when' which targets it is for",
                               built.name));
        }

        const auto kind{in.field("kind")};
        const auto kind_name{kind ? kind->enumerator() : std::string_view{}};
        built.kind = kind_name == "static_lib"    ? artifact_kind::STATIC_LIB
                     : kind_name == "dynamic_lib" ? artifact_kind::DYNAMIC_LIB
                     : kind_name == "object"      ? artifact_kind::OBJECT
                     : kind_name == "tests"       ? artifact_kind::TESTS
                                                  : artifact_kind::EXE;

        const auto root{text_of(in, "root")};
        built.root = rooted(root);
        if (root.empty() || !path_utils::is_file(built.root)) {
            report(where("artifacts", index, "root"),
                   fmt::format("No source file '{}' in the package's folder", root));
        }

        const auto c{in.field("c")};
        for (const auto& dir : texts_of(c, "include_dirs")) {
            built.include_dirs.emplace_back(rooted(dir).string());
        }
        built.defines = texts_of(c, "defines");
        for (const auto& source : texts_of(c, "sources")) {
            built.c_sources.emplace_back(rooted(source));
        }
        built.c_flags = texts_of(c, "flags");

        const auto link{in.field("link")};
        built.libraries = texts_of(link, "libraries");
        if (const auto runtime{link ? link->field("c_runtime") : stdx::none}) {
            built.c_runtime = std::string{runtime->enumerator()};
        }
        if (const auto mingw{link ? link->field("mingw_dir") : stdx::none}) {
            if (const auto held{mingw->some()}) { built.mingw_dir = rooted(held->text()); }
        }
        if (const auto libc{link ? link->field("libc_dir") : stdx::none}) {
            if (const auto held{libc->some()}) { built.libc_dir = rooted(held->text()); }
        }
        for (const auto& dir : texts_of(link, "search_dirs")) {
            built.search_dirs.emplace_back(rooted(dir));
        }
        usize input_index{0};
        for (const auto& input : texts_of(link, "inputs")) {
            built.inputs.emplace_back(rooted(input));
            if (!path_utils::is_file(built.inputs.back())) {
                report(where("artifacts", index, "link", "inputs", input_index),
                       fmt::format("No file '{}' in the package's folder", input));
            }
            ++input_index;
        }

        const auto emit_h{in.field("emit_h")};
        built.emit_h = emit_h && emit_h->flag();
        const auto emit{in.field("emit")};
        for (const auto& each : emit ? emit->items() : std::vector<value>{}) {
            const auto form{each.enumerator()};
            const auto form_kind{form == "gir"       ? emit_kind::GIR
                                 : form == "uir"     ? emit_kind::UIR
                                 : form == "llvm_ir" ? emit_kind::LLVM_IR
                                 : form == "llvm_bc" ? emit_kind::LLVM_BC
                                                     : emit_kind::ASM};
            if (std::ranges::find(built.emit, form_kind) == built.emit.end()) {
                built.emit.emplace_back(form_kind);
            }
        }
        built.required_features = texts_of(in, "required_features");
        check_declared(built.required_features, where("artifacts", index, "required_features"));

        // Only an executable has a stack of its own to size
        const auto stack{in.field("stack_size")};
        if (const auto held{stack ? stack->some() : stdx::none}) {
            built.stack_size = held->number().value_or(0);
            const auto runs{built.kind == artifact_kind::EXE || built.kind == artifact_kind::TESTS};
            if (*built.stack_size == 0) {
                report(where("artifacts", index, "stack_size"),
                       "A stack size is at least one byte");
            } else if (!runs) {
                report(where("artifacts", index, "stack_size"),
                       fmt::format("'{}' isn't an executable, so it has no stack to size",
                                   built.name));
            }
        }
        out_.artifacts.emplace_back(std::move(built));
    }

    // Reports each of `names` that isn't a feature the package declares, at its place under `at`
    auto check_declared(const std::vector<std::string>& names, const steps& at) -> void {
        for (usize i{0}; i < names.size(); ++i) {
            if (out_.find_feature(names[i])) { continue; }
            report_under(
                at, i, fmt::format("The package declares no feature named '{}'", names[i]));
        }
    }

    auto report_under(const steps& at, usize index, std::string message) -> void {
        auto here{at};
        here.emplace_back(step_of(index));
        problems_.emplace_back(sema::error::INVALID_MANIFEST, std::move(message), std::move(here));
    }

    // What a feature enables: a feature, `dep:<name>` or `<dependency>/<feature>`
    auto check_enables(const std::vector<std::string>& names, const steps& at) -> void {
        for (usize i{0}; i < names.size(); ++i) {
            const std::string_view written{names[i]};
            const auto             slash{written.find('/')};
            const auto named{written.starts_with("dep:")       ? written.substr(4)
                             : slash != std::string_view::npos ? written.substr(0, slash)
                                                               : std::string_view{}};
            if (named.empty()) {
                if (!out_.find_feature(written)) {
                    report_under(
                        at, i, fmt::format("The package declares no feature named '{}'", written));
                }
                continue;
            }
            const auto found{out_.find_dependency(named)};
            if (!found) {
                report_under(at, i, fmt::format("The package has no dependency named '{}'", named));
            } else if (written.starts_with("dep:") && !found->optional) {
                report_under(at,
                             i,
                             fmt::format("'{}' is always part of the package, so no feature "
                                         "turns it on; make it '.optional = true'",
                                         named));
            }
        }
    }

    // A `Condition` as the schema writes it, one that always holds when nothing was written
    [[nodiscard]] static auto condition_of(const stdx::option<value>& in) -> condition {
        using kind = condition::kind;
        if (!in) { return {}; }
        const auto [name, held]{in->variant()};
        if (name == "all" || name == "any" || name == "none_of") {
            condition out{.what = name == "all"   ? kind::ALL
                                  : name == "any" ? kind::ANY
                                                  : kind::NONE_OF};
            for (const auto& each : held ? held->items() : std::vector<value>{}) {
                out.parts.emplace_back(condition_of(each));
            }
            return out;
        }
        const auto what{name == "os"       ? kind::OS
                        : name == "arch"   ? kind::ARCH
                        : name == "abi"    ? kind::ABI
                        : name == "family" ? kind::FAMILY
                                           : kind::ALWAYS};
        return {.what = what, .value = held ? std::string{held->enumerator()} : std::string{}};
    }

    auto decode_dependencies(const value& package) -> void {
        const auto dependencies{package.field("dependencies")};
        usize      index{0};
        for (const auto& each : dependencies ? dependencies->items() : std::vector<value>{}) {
            dependency read{.name = text_of(each, "name"), .folder = {}};
            const auto path{optional_text(each, "path")};
            if (!is_name(read.name)) {
                report(where("dependencies", index, "name"),
                       "A dependency's name is letters, digits, '_' and '-'");
            } else if (read.name == mod::PACKAGE_IMPORT) {
                report(
                    where("dependencies", index, "name"),
                    fmt::format(
                        "'import {0};' is the package itself, so a dependency can't be named '{0}'",
                        mod::PACKAGE_IMPORT));
            } else if (out_.find_dependency(read.name)) {
                report(where("dependencies", index, "name"),
                       fmt::format("The package already has a dependency named '{}'", read.name));
            } else if (path.empty()) {
                report(where("dependencies", index),
                       fmt::format("Dependency '{}' doesn't say where it is; give it a '.path'",
                                   read.name));
            } else if (read.folder = rooted(path);
                       !path_utils::is_file(read.folder / file_cache::MANIFEST_NAME)) {
                report(where("dependencies", index, "path"),
                       fmt::format("No package at '{}': there is no '{}' in it",
                                   path,
                                   file_cache::MANIFEST_NAME));
            } else {
                read.features = texts_of(each, "features");
                const auto defaults{each.field("default_features")};
                const auto optional{each.field("optional")};
                read.default_features = !defaults || defaults->flag();
                read.optional         = optional && optional->flag();
                read.when             = condition_of(each.field("when"));
                out_.dependencies.emplace_back(std::move(read));
            }
            ++index;
        }
    }

    auto decode_features(const value& package) -> void {
        const auto features{package.field("features")};
        usize      index{0};
        for (const auto& each : features ? features->items() : std::vector<value>{}) {
            feature read{.name = text_of(each, "name"), .enables = texts_of(each, "enables")};
            if (!is_name(read.name)) {
                report(where("features", index, "name"),
                       "A feature's name is letters, digits, '_' and '-'");
            } else if (out_.find_feature(read.name)) {
                report(where("features", index, "name"),
                       fmt::format("The package already has a feature named '{}'", read.name));
            } else {
                out_.features.emplace_back(std::move(read));
            }
            ++index;
        }
        // A feature may enable one declared after it, so every name is known first
        for (usize i{0}; i < out_.features.size(); ++i) {
            check_enables(out_.features[i].enables, where("features", i, "enables"));
        }
        out_.default_features = texts_of(package, "default_features");
        check_declared(out_.default_features, where("default_features"));
    }

    auto decode_profiles(const stdx::option<value>& in) -> void {
        std::vector<declared_profile> declared;
        usize                         index{0};
        for (const auto& each : in ? in->items() : std::vector<value>{}) {
            declared_profile read{.name       = text_of(each, "name"),
                                  .inherits   = optional_text(each, "inherits"),
                                  .mode       = stdx::none,
                                  .strip      = stdx::none,
                                  .lto        = stdx::none,
                                  .debug_info = stdx::none,
                                  .index      = index};
            if (const auto mode{each.field("mode")}) {
                if (const auto held{mode->some()}) {
                    read.mode = cmd::build::parse_optimize_mode(held->enumerator());
                }
            }
            if (const auto strip{each.field("strip")}) {
                if (const auto held{strip->some()}) { read.strip = held->flag(); }
            }
            if (const auto lto{each.field("lto")}) {
                if (const auto held{lto->some()}) { read.lto = held->flag(); }
            }
            if (const auto debug{each.field("debug_info")}) {
                if (const auto held{debug->some()}) { read.debug_info = held->flag(); }
            }

            const bool repeated{
                std::ranges::contains(declared, read.name, &declared_profile::name)};
            if (!is_name(read.name)) {
                report(where("profiles", index, "name"),
                       "A profile's name is letters, digits, '_' and '-'");
            } else if (repeated) {
                report(where("profiles", index, "name"),
                       fmt::format("The package already has a profile named '{}'", read.name));
            } else {
                declared.emplace_back(std::move(read));
            }
            ++index;
        }

        // `debug` and `release` are there whether or not the manifest declares them
        const auto builtin_profile{[](std::string_view name) -> stdx::option<profile> {
            if (name == "debug") { return profile{.name = "debug"}; }
            if (name == "release") {
                return profile{.name = "release", .mode = sema::optimize_mode::RELEASE_FAST};
            }
            return stdx::none;
        }};
        const auto find{[&](std::string_view name) -> stdx::option<const declared_profile&> {
            const auto found{std::ranges::find(declared, name, &declared_profile::name)};
            if (found == declared.end()) { return stdx::none; }
            return *found;
        }};

        // A profile's settings: its own over what it inherits, a cycle failing where it closes
        const auto resolve{[&](const declared_profile& from) -> stdx::option<profile> {
            std::vector<gsl::not_null<const declared_profile*>> chain{&from};
            stdx::option<profile>                               base{builtin_profile(from.name)};
            ankerl::unordered_dense::set<std::string_view>      seen{from.name};
            for (auto at{&from}; !at->inherits.empty();) {
                if (!seen.insert(at->inherits).second) {
                    report(where("profiles", at->index, "inherits"),
                           fmt::format("Profile '{}' inherits from itself", at->inherits));
                    return stdx::none;
                }
                if (const auto parent{find(at->inherits)}) {
                    chain.emplace_back(parent.get());
                    at = parent.get();
                    if (at->inherits.empty()) { base = builtin_profile(at->name); }
                    continue;
                }
                base = builtin_profile(at->inherits);
                if (!base) {
                    report(where("profiles", at->index, "inherits"),
                           fmt::format("The package has no profile named '{}'", at->inherits));
                    return stdx::none;
                }
                break;
            }

            auto settled{base.value_or(profile{})};
            for (const auto& each : chain | std::views::reverse) {
                if (each->mode) { settled.mode = *each->mode; }
                if (each->strip) { settled.strip = *each->strip; }
                if (each->lto) { settled.lto = *each->lto; }
                if (each->debug_info) { settled.debug_info = each->debug_info; }
            }
            settled.name = from.name;
            return settled;
        }};

        for (const std::string_view name : {"debug", "release"}) {
            const auto own{find(name)};
            if (auto settled{own ? resolve(*own) : builtin_profile(name)}) {
                out_.profiles.emplace_back(std::move(*settled));
            }
        }
        for (const auto& each : declared) {
            if (each.name == "debug" || each.name == "release") { continue; }
            if (auto settled{resolve(each)}) { out_.profiles.emplace_back(std::move(*settled)); }
        }
    }

  private:
    manifest&             out_;
    std::vector<problem>& problems_;
};

// The text the manifest writes for `.ghoti`, read from its syntax alone
[[nodiscard]] auto written_requirement(const data_file& file)
    -> stdx::option<std::pair<std::string, ast::node_id>> {
    const auto at{where("ghoti")};
    const auto node{file.written(at)};
    const auto text{file.module().ast.get_as_opt<ast::string_expr>(node)};
    if (!text) { return stdx::none; }
    return std::pair{std::string{text->value}, node};
}

} // namespace

auto is_name(std::string_view name) -> bool {
    return !name.empty() && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

auto manifest::find_artifact(std::string_view named) const -> stdx::option<const artifact&> {
    const auto found{std::ranges::find(artifacts, named, &artifact::name)};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_profile(std::string_view named) const -> stdx::option<const profile&> {
    const auto found{std::ranges::find(profiles, named, &profile::name)};
    if (found == profiles.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_feature(std::string_view named) const -> stdx::option<const feature&> {
    const auto found{std::ranges::find(features, named, &feature::name)};
    if (found == features.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_dependency(std::string_view named) const -> stdx::option<const dependency&> {
    const auto found{std::ranges::find(dependencies, named, &dependency::name)};
    if (found == dependencies.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_artifact(std::string_view named, const target::target_facts& target) const
    -> stdx::option<const artifact&> {
    const auto found{std::ranges::find_if(artifacts, [&](const artifact& each) {
        return each.name == named && each.when.holds(target);
    })};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

namespace {

[[nodiscard]] auto is_library(const artifact& each) -> bool {
    return each.kind == artifact_kind::STATIC_LIB || each.kind == artifact_kind::DYNAMIC_LIB;
}

} // namespace

auto manifest::library() const -> stdx::option<const artifact&> {
    const auto found{std::ranges::find_if(artifacts, is_library)};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

auto manifest::library(const target::target_facts& target) const -> stdx::option<const artifact&> {
    const auto found{std::ranges::find_if(artifacts, [&](const artifact& each) {
        return is_library(each) && each.when.holds(target);
    })};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

auto manifest::main_artifact(const target::target_facts& target) const
    -> stdx::option<const artifact&> {
    if (const auto lib{library(target)}) { return lib; }
    stdx::option<const artifact&> only;
    for (const auto& each : artifacts) {
        if (each.kind != artifact_kind::EXE || !each.when.holds(target)) { continue; }
        // Two that share a root are one program built two ways
        std::error_code ec;
        if (only && only->root != each.root &&
            !std::filesystem::equivalent(only->root, each.root, ec)) {
            return stdx::none;
        }
        if (!only) { only.emplace(each); }
    }
    return only;
}

auto condition::holds(const target::target_facts& target) const -> bool {
    const auto part_holds{[&](const condition& part) { return part.holds(target); }};
    switch (what) {
    case kind::ALWAYS:  return true;
    case kind::OS:      return target.os == value;
    case kind::ARCH:    return target.arch == value;
    case kind::ABI:     return target.abi == value;
    case kind::FAMILY:  return target.family == value;
    case kind::ALL:     return std::ranges::all_of(parts, part_holds);
    case kind::ANY:     return std::ranges::any_of(parts, part_holds);
    case kind::NONE_OF: return std::ranges::none_of(parts, part_holds);
    }
    return true;
}

auto find_manifest(const std::filesystem::path& folder) -> stdx::option<std::filesystem::path> {
    auto candidate{file_cache::project_root(folder) / file_cache::MANIFEST_NAME};
    if (!path_utils::is_file(candidate)) { return stdx::none; }
    return candidate;
}

auto load(const std::filesystem::path& path, std::ostream& error_stream)
    -> stdx::result<manifest, clap::error> {
    data_file file{PACKAGE, error_stream};
    TRY(file.read(path));

    // An older compiler says which one the package needs, not which field it doesn't know
    if (const auto needs{written_requirement(file)}) {
        const auto wanted{requirement::parse(needs->first)};
        const auto running{version::parse(GHOTI_VERSION_STR)};
        if (!wanted) {
            file.refuse(
                needs->second,
                sema::error::INVALID_MANIFEST,
                fmt::format("'{}' is not a version requirement, which is written as '>=0.4.0'",
                            needs->first));
            return file.failed();
        }
        // A pre-release of the compiler counts as the release it leads to
        if (running && !wanted->matches(running->release())) {
            file.refuse(needs->second,
                        sema::error::INVALID_MANIFEST,
                        fmt::format("This package needs ghoti {}, and this is ghoti {}",
                                    needs->first,
                                    GHOTI_VERSION_STR));
            return file.failed();
        }
    }

    std::error_code      ec;
    manifest             read{.path    = std::filesystem::absolute(path, ec),
                              .root    = std::filesystem::absolute(path, ec).parent_path(),
                              .name    = {},
                              .version = {}};
    std::vector<problem> problems;
    TRY(file.evaluate([&](const value& package) { decoder{read, problems}.decode(package); }));
    TRY(file.settle(std::move(problems)));
    return read;
}

} // namespace ghoti::package
