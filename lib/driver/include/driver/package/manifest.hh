#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/package/semver.hh"
#include "sema/context.hh"
#include "target/triple.hh"

namespace ghoti::package {

enum class artifact_kind : u8 {
    EXE,
    STATIC_LIB,
    DYNAMIC_LIB,
    OBJECT,
    TESTS,
};

// A form of an artifact's code a build writes beside it
enum class emit_kind : u8 {
    GIR,
    UIR,
    LLVM_IR,
    LLVM_BC,
    ASM,
    H,
};

// When a dependency or an artifact is part of a build, by the target the build is for
struct condition {
    enum class kind : u8 {
        ALWAYS,
        OS,
        ARCH,
        ABI,
        FAMILY,
        ALL,
        ANY,
        NONE_OF,
    };

    kind what{kind::ALWAYS};
    // The name an `os`, `arch`, `abi` or `family` condition compares the target's with
    std::string value{};
    // What an `all`, `any` or `none_of` condition is made of
    std::vector<condition> parts{};

    [[nodiscard]] auto holds(const target::target_facts& target) const -> bool;
};

// Another package this one imports, its folder already made absolute
struct dependency {
    std::string              name;
    std::filesystem::path    folder;
    std::vector<std::string> features{};
    bool                     default_features{true};
    bool                     optional{false};
    condition                when{};
};

// Something a package builds, its paths already made absolute from the package's folder
struct artifact {
    std::string              name;
    artifact_kind            kind{artifact_kind::EXE};
    std::filesystem::path    root;
    std::vector<std::string> include_dirs{};
    std::vector<std::string> defines{};
    // C the build compiles and links in, and what clang is handed as written when it does
    std::vector<std::filesystem::path> c_sources{};
    std::vector<std::string>           c_flags{};
    std::vector<std::string>           libraries{};
    std::vector<std::filesystem::path> search_dirs{};
    std::vector<std::filesystem::path> inputs{};
    // `link.c_runtime` by its enumerator, `detect` when the manifest leaves it out
    std::string c_runtime{"detect"};
    // `link.mingw_dir` from the package's folder, empty when the manifest leaves it out
    std::filesystem::path mingw_dir{};
    // `link.libc_dir` from the package's folder, empty when the manifest leaves it out
    std::filesystem::path  libc_dir{};
    bool                   emit_h{false};
    std::vector<emit_kind> emit{};
    // How far an executable's stack may grow, the linker's default when left out
    stdx::option<u64> stack_size{};
    // The features that have to be on for it to be built
    std::vector<std::string> required_features{};
    condition                when{};
};

// A program the package runs before it is built, its paths already made absolute
struct script {
    std::filesystem::path              root;
    std::vector<std::filesystem::path> inputs{};
    std::vector<std::string>           env{};
};

// What a package's script answered with, its paths already made absolute
struct script_output {
    // The folder it was given to write into, which all in it is the package's
    std::filesystem::path out_dir{};
    // Ghoti files it wrote, each imported by the package under its file's name
    std::vector<std::filesystem::path> generated{};
    std::vector<std::string>           features{};
    std::vector<std::string>           include_dirs{};
    std::vector<std::string>           defines{};
    // C the build compiles and links in, and what clang is handed as written when it does
    std::vector<std::filesystem::path> c_sources{};
    std::vector<std::string>           c_flags{};
    std::vector<std::string>           libraries{};
    std::vector<std::filesystem::path> search_dirs{};
    std::vector<std::filesystem::path> inputs{};
    std::string                        c_runtime{"detect"};
    std::filesystem::path              mingw_dir{};
    std::filesystem::path              libc_dir{};
};

// A switch code reads as `@cfg(feature.<name>)`, and what it turns on with it
struct feature {
    std::string name;
    // Another feature, an optional dependency as `dep:<name>`, or `<dependency>/<feature>`
    std::vector<std::string> enables{};
};

// A profile with what it inherits already folded in
struct profile {
    std::string         name;
    sema::optimize_mode mode{sema::optimize_mode::DEBUG};
    bool                strip{false};
    bool                lto{false};
    // Left out, the mode decides: on in debug, off in a release mode
    stdx::option<bool> debug_info{};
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
    std::vector<dependency>  dependencies{};
    std::vector<feature>     features{};
    std::vector<std::string> default_features{};
    std::vector<artifact>    artifacts{};
    // `debug` and `release` first, as declared or as they are when nothing declares them
    std::vector<profile> profiles{};
    stdx::option<script> build_script{};
    // What `@comptimeSeed()` gives in the package's builds, unless `--comptime-seed` says
    stdx::option<u64> comptime_seed{};

    // The first artifact of that name, for whichever target
    [[nodiscard]] auto find_artifact(std::string_view named) const -> stdx::option<const artifact&>;
    // The artifact of that name built for `target`
    [[nodiscard]] auto find_artifact(std::string_view            named,
                                     const target::target_facts& target) const
        -> stdx::option<const artifact&>;
    [[nodiscard]] auto find_profile(std::string_view named) const -> stdx::option<const profile&>;
    [[nodiscard]] auto find_feature(std::string_view named) const -> stdx::option<const feature&>;
    [[nodiscard]] auto find_dependency(std::string_view named) const
        -> stdx::option<const dependency&>;
    // The artifact another package's `import` of this one reaches: its first library
    [[nodiscard]] auto library() const -> stdx::option<const artifact&>;
    // Its first library built for `target`
    [[nodiscard]] auto library(const target::target_facts& target) const
        -> stdx::option<const artifact&>;
    // What the package is known by for `target`: its library, else the only program it builds
    [[nodiscard]] auto main_artifact(const target::target_facts& target) const
        -> stdx::option<const artifact&>;
};

// Whether `name` can name a package, artifact, feature or profile: letters, digits, `_`, `-`
[[nodiscard]] auto is_name(std::string_view name) -> bool;

// The nearest `ghoti.gh` in `folder` or a folder above it
[[nodiscard]] auto find_manifest(const std::filesystem::path& folder)
    -> stdx::option<std::filesystem::path>;

// Reads the manifest at `path`, reporting what is wrong with it to `error_stream`
[[nodiscard]] auto load(const std::filesystem::path& path, std::ostream& error_stream)
    -> stdx::result<manifest, clap::error>;

} // namespace ghoti::package
