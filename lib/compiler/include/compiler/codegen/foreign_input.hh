#pragma once

#include <filesystem>

#include <gsl/span>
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
    ASSEMBLY,              // `.s`
    PREPROCESSED_ASSEMBLY, // `.S`, which needs a C preprocessor ghoti doesn't have
    LLVM_IR,               // `.ll` `.bc`
};

[[nodiscard]] auto input_kind_of(const std::filesystem::path& path) -> input_kind;

// Whether an input of this kind is turned into an object before it links
[[nodiscard]] constexpr auto is_compiled_input(input_kind kind) noexcept -> bool {
    return kind == input_kind::ASSEMBLY || kind == input_kind::LLVM_IR;
}

// Assembles a `.s` file, or compiles a `.ll` / `.bc` one, into an object at `output_path`
[[nodiscard]] auto compile_foreign_input(const std::filesystem::path& input_path,
                                         const target_options&        target_opts,
                                         const optimizer_options&     opt_options,
                                         const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic>;

// Builds the compiler builtins archive if one of `objects` calls into it and none is set yet. An
// input that isn't an object the reader knows is left for the linker to judge
[[nodiscard]] auto add_input_compiler_rt(extra_linker_options&                  linker_opts,
                                         const target_options&                  target_opts,
                                         gsl::span<const std::filesystem::path> objects)
    -> stdx::result<void, diagnostic>;

// Links or archives `objects` on their own into what `type` names, with no ghoti code among them
[[nodiscard]] auto link_objects(gsl::span<const std::filesystem::path> objects,
                                const std::filesystem::path&           output_path,
                                output_type                            type,
                                const target_options&                  target_opts,
                                const extra_linker_options&            linker_opts = {})
    -> stdx::result<void, diagnostic>;

} // namespace ghoti::codegen
