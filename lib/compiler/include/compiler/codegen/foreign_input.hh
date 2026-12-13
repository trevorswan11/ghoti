#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"

namespace ghoti::codegen {

// What a build input is, told by its extension
enum class input_kind : u8 {
    GHOTI,                 // `.gh`, and any extension not listed here
    OBJECT,                // `.o` `.obj`
    ARCHIVE,               // `.a` `.lib`
    SHARED_LIBRARY,        // `.so` `.so.1` `.dylib` `.dll` `.tbd`
    ASSEMBLY,              // `.s`
    PREPROCESSED_ASSEMBLY, // `.S`, which needs a C preprocessor ghoti doesn't have
    LLVM_IR,               // `.ll` `.bc`
    FOREIGN_SOURCE,        // `.c` `.cpp` `.asm` ..., which another compiler builds
};

[[nodiscard]] auto input_kind_of(const std::filesystem::path& path) -> input_kind;

// Whether an input of this kind is turned into an object before it links
[[nodiscard]] constexpr auto is_compiled_input(input_kind kind) noexcept -> bool {
    return kind == input_kind::ASSEMBLY || kind == input_kind::LLVM_IR;
}

// Why ghoti can't take an input of this kind at all, none for one it can
[[nodiscard]] auto refused_input(const std::filesystem::path& path, input_kind kind)
    -> stdx::option<std::string>;

// Assembles an `ASSEMBLY` input, or compiles an `LLVM_IR` one, into an object at `output_path`
[[nodiscard]] auto compile_foreign_input(const std::filesystem::path& input_path,
                                         input_kind                   kind,
                                         const target_options&        target_opts,
                                         const optimizer_options&     opt_options,
                                         const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic>;

// An `LLVM_IR` input as the build compiles it: its optimized IR, or its assembly when `assembly`
[[nodiscard]] auto foreign_input_text(const std::filesystem::path& input_path,
                                      const target_options&        target_opts,
                                      const optimizer_options&     opt_options,
                                      bool assembly) -> stdx::result<std::string, diagnostic>;

// Builds the compiler builtins archive if one of `objects` calls into it and none is set yet. An
// input the object reader doesn't know, such as a shared library, is left for the linker to judge
[[nodiscard]] auto add_input_compiler_rt(extra_linker_options&                  linker_opts,
                                         const target_options&                  target_opts,
                                         gsl::span<const std::filesystem::path> objects)
    -> stdx::result<void, diagnostic>;

// Links or archives `objects` on their own into what `type` names, with no ghoti code among them.
// An executable's entry point is one of theirs, and an object is all of them merged into one
[[nodiscard]] auto link_objects(gsl::span<const std::filesystem::path> objects,
                                const std::filesystem::path&           output_path,
                                output_type                            type,
                                const target_options&                  target_opts,
                                const extra_linker_options&            linker_opts = {})
    -> stdx::result<void, diagnostic>;

// The symbol a program with no entry code of ghoti's starts at
[[nodiscard]] auto entry_symbol_of(stdx::option<std::string_view> triple_str) -> std::string_view;

} // namespace ghoti::codegen
