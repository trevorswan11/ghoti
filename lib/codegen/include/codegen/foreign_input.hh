#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/error.hh"
#include "codegen/linker.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "target/options.hh"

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
    C_SOURCE,              // `.c`, which the build compiles with the clang it links
    FOREIGN_SOURCE,        // `.cpp` `.asm` ..., which another compiler builds
};

[[nodiscard]] auto input_kind_of(const std::filesystem::path& path) -> input_kind;

// Whether an input of this kind is turned into an object before it links
[[nodiscard]] constexpr auto is_compiled_input(input_kind kind) noexcept -> bool {
    return kind == input_kind::ASSEMBLY || kind == input_kind::LLVM_IR ||
           kind == input_kind::C_SOURCE;
}

// Why ghoti can't take an input of this kind at all, none for one it can
[[nodiscard]] auto refused_input(const std::filesystem::path& path, input_kind kind)
    -> stdx::option<std::string>;

// Assembles an `ASSEMBLY` input, or compiles an `LLVM_IR` one, into an object at `output_path`
[[nodiscard]] auto compile_foreign_input(const std::filesystem::path&  input_path,
                                         input_kind                    kind,
                                         const target::target_options& target_opts,
                                         const optimizer_options&      opt_options,
                                         const std::filesystem::path&  output_path)
    -> stdx::result<void, diagnostic>;

// What `foreign_input_dump` shows of an input
enum class foreign_dump : u8 {
    LLVM_IR,
    LLVM_BITCODE,
    ASSEMBLY,
};

// An `LLVM_IR` input as the build compiles it: its optimized IR as text or bitcode, or its assembly
[[nodiscard]] auto foreign_input_dump(const std::filesystem::path&  input_path,
                                      const target::target_options& target_opts,
                                      const optimizer_options&      opt_options,
                                      foreign_dump what) -> stdx::result<std::string, diagnostic>;

// Builds the compiler builtins archive if one of `objects` calls into it and none is set yet
[[nodiscard]] auto add_input_compiler_rt(extra_linker_options&                  linker_opts,
                                         const target::target_options&          target_opts,
                                         gsl::span<const std::filesystem::path> objects)
    -> stdx::result<void, diagnostic>;

// Links, archives or merges `objects` into what `type` names, with no ghoti code among them
[[nodiscard]] auto link_objects(gsl::span<const std::filesystem::path> objects,
                                const std::filesystem::path&           output_path,
                                output_type                            type,
                                const target::target_options&          target_opts,
                                const extra_linker_options&            linker_opts = {})
    -> stdx::result<void, diagnostic>;

// Whether one of `objects` defines `symbol`, none when an input can't be read to tell
[[nodiscard]] auto defines_symbol(gsl::span<const std::filesystem::path> objects,
                                  const llvm::Triple&                    triple,
                                  std::string_view symbol) -> stdx::option<bool>;

// The symbols the object, bitcode or archive at `object` leaves undefined, as written there
[[nodiscard]] auto undefined_symbols(const std::filesystem::path& object)
    -> std::vector<std::string>;

// A symbol one of a link's inputs leaves undefined, by the name its source gives it
struct unresolved_symbol {
    std::filesystem::path input;
    std::string           name;
};

// What the objects, bitcode and archives in `objects` leave undefined and none of them defines
[[nodiscard]] auto unresolved_symbols(gsl::span<const std::filesystem::path> objects,
                                      const llvm::Triple& triple) -> std::vector<unresolved_symbol>;

// Whether one of `objects` holds thread-local data, in a COFF `.tls` section or as bitcode
[[nodiscard]] auto uses_thread_locals(gsl::span<const std::filesystem::path> objects) -> bool;

// The symbol a program with no entry code of ghoti's starts at
[[nodiscard]] auto entry_symbol_of(stdx::option<std::string_view> triple_str) -> std::string_view;

} // namespace ghoti::codegen
