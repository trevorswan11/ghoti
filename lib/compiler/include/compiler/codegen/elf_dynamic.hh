#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::codegen {

// The file `-l<library>` names in `search_dirs`, as lld's ELF driver searches for one
[[nodiscard]] auto find_elf_library(std::string_view                       library,
                                    gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<std::filesystem::path>;

// The shared objects an ELF link takes from `inputs` and the `-l libraries` it names
[[nodiscard]] auto linked_shared_objects(gsl::span<const std::filesystem::path> inputs,
                                         gsl::span<const std::string>           libraries,
                                         gsl::span<const std::filesystem::path> search_dirs)
    -> std::vector<std::filesystem::path>;

// The program interpreter in `elf`'s `PT_INTERP`, when it is an executable for `triple`'s machine
[[nodiscard]] auto read_program_interpreter(const std::filesystem::path& elf,
                                            const llvm::Triple&          triple)
    -> stdx::option<std::string>;

// The dynamic linker an executable for `triple` names, this machine's own for a native target
[[nodiscard]] auto dynamic_linker(const llvm::Triple& triple) -> stdx::option<std::string>;

// Whether programs for `triple` run on this machine
[[nodiscard]] auto is_native_target(const llvm::Triple& triple) -> bool;

} // namespace ghoti::codegen
