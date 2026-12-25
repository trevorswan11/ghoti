#pragma once

#include <filesystem>
#include <string>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/error.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "target/options.hh"

namespace ghoti::codegen {

struct compiler_rt_options;

// Builds the builtins archive from ghoti sources; `runtime` implements it, as it runs the pipeline
class compiler_rt_builder {
  public:
    compiler_rt_builder()                                              = default;
    compiler_rt_builder(const compiler_rt_builder&)                    = delete;
    compiler_rt_builder(compiler_rt_builder&&)                         = delete;
    auto operator=(const compiler_rt_builder&) -> compiler_rt_builder& = delete;
    auto operator=(compiler_rt_builder&&) -> compiler_rt_builder&      = delete;
    virtual ~compiler_rt_builder()                                     = default;

    // The archive `object` needs. `none` when it calls no runtime libcall or no sources exist
    [[nodiscard]] virtual auto resolve(const target::target_options& target_opts,
                                       const std::filesystem::path&  object,
                                       const compiler_rt_options&    options) const
        -> stdx::result<stdx::option<std::filesystem::path>, diagnostic> = 0;

    // The target's archive whatever calls into it. `none` with no compiler_rt sources
    [[nodiscard]] virtual auto build(const target::target_options& target_opts,
                                     const compiler_rt_options&    options) const
        -> stdx::result<stdx::option<std::filesystem::path>, diagnostic> = 0;
};

// How the compiler builtins archive is located and built when `builtins` isn't given
struct compiler_rt_options {
    gsl::not_null<const compiler_rt_builder*> builder;
    // The root `compiler_rt.gh`; `GHOTI_COMPILER_RT` default, then `lib/compiler_rt`
    stdx::option<std::filesystem::path> root{};
};

// A symbol a program imports from an `extern("lib", ...)` library
struct library_import {
    std::string library;
    std::string symbol;
    bool        data{false};
};

struct extra_linker_options {
    gsl::span<std::filesystem::path> objects{};
    gsl::span<std::filesystem::path> library_paths{};
    gsl::span<std::string>           libraries{};
    // Compiler builtins archive, linked after every other input so it only fills in what's missing
    stdx::option<std::filesystem::path> builtins{};
    // Builds `builtins` from ghoti sources when the object calls a runtime libcall; unset skips it
    stdx::option<compiler_rt_options> compiler_rt{};
    // What each library supplies; a Windows import library that can't be found is written from it
    gsl::span<const library_import> imports{};
    // Whether the symbol table and anything else only a debugger reads is left out of the image
    bool strip{false};
    // Whether bitcode among the inputs is optimized together and compiled by the linker
    bool lto{false};
    // Whether the image gets a debug file beside it: a PDB for MSVC, a dSYM bundle for macOS
    bool debug_info{false};
    // Objects the build compiled from C, whose C library calls link from the target's C runtime
    gsl::span<const std::filesystem::path> c_objects{};
    // Those of `objects` that are the program's own code units, which read each other's symbols
    gsl::span<const std::filesystem::path> units{};
    // The symbol an executable starts at; unset is ghoti's own entry code for the target
    stdx::option<std::string> entry{};
    // The C runtime the link brings: the target's when asked, MinGW's when an archive needs it
    c_runtime runtime{c_runtime::DETECT};
    // The folder an ELF link takes its C library and start objects from; unset is this machine's
    stdx::option<std::filesystem::path> libc_dir{};
    // What `@cfg (link_libc)` told the code being linked, unset for code no build compiled
    stdx::option<bool> link_libc{};
    // The MinGW lib directory that runtime comes from; unset is the one that ships with ghoti
    stdx::option<std::filesystem::path> mingw_dir{};
    // Bytes an executable's stack may grow to; unset is `DEFAULT_STACK_SIZE`, or wasm's own
    stdx::option<u64> stack_size{};
};

// More than the 1 MiB Windows and 8 MiB macOS give a main thread, which a large local overflows
inline constexpr u64 DEFAULT_STACK_SIZE{stdx::sizes::mib(16UZ)};
// A wasm stack is reserved in linear memory up front, so it starts smaller
inline constexpr u64 WASM_STACK_SIZE{stdx::sizes::mib(1UZ)};

[[nodiscard]] auto link_executable(const std::filesystem::path&  object_file,
                                   const std::filesystem::path&  output_file,
                                   const target::target_options& target_opts,
                                   const extra_linker_options&   linker_opts = {})
    -> stdx::result<void, diagnostic>;

// Archives `object_files`. An archive among them gives its members, not itself as one
[[nodiscard]] auto create_static_library(const std::filesystem::path&           output_file,
                                         gsl::span<const std::filesystem::path> object_files,
                                         const target::target_options&          target_opts)
    -> stdx::result<void, diagnostic>;

// Merges `object_files` into the one object at `output_file`, for ELF and wasm targets only
[[nodiscard]] auto link_relocatable(gsl::span<const std::filesystem::path> object_files,
                                    const std::filesystem::path&           output_file,
                                    const target::target_options&          target_opts)
    -> stdx::result<void, diagnostic>;

[[nodiscard]] auto link_dynamic_library(const std::filesystem::path&  object_file,
                                        const std::filesystem::path&  output_file,
                                        const target::target_options& target_opts,
                                        const extra_linker_options&   linker_opts = {})
    -> stdx::result<void, diagnostic>;

} // namespace ghoti::codegen
