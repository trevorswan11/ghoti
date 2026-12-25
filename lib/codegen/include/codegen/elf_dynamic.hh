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

// The names `image`'s `DT_NEEDED` entries load, none when it isn't a linked ELF image
[[nodiscard]] auto needed_libraries(const std::filesystem::path& image) -> std::vector<std::string>;

// Whether `image` is a linked ELF image with a thread-local segment of its own
[[nodiscard]] auto keeps_thread_locals(const std::filesystem::path& image) -> bool;

// Whether `name` is the file a C library installs itself as
[[nodiscard]] auto is_c_library_name(std::string_view name) -> bool;

// One of the link's shared objects that is a C library or loads one, and that library's name
struct c_library_dependency {
    std::filesystem::path object;
    std::string           name;
};

// The first of `shared` that reaches a C library through the objects it and they load
[[nodiscard]] auto find_c_library_dependency(gsl::span<const std::filesystem::path> shared,
                                             gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<c_library_dependency>;

// The program interpreter in `elf`'s `PT_INTERP`, when it is an executable for `triple`'s machine
[[nodiscard]] auto read_program_interpreter(const std::filesystem::path& elf,
                                            const llvm::Triple&          triple)
    -> stdx::option<std::string>;

// The dynamic linker an executable for `triple` names, this machine's own for a native target
[[nodiscard]] auto dynamic_linker(const llvm::Triple& triple) -> stdx::option<std::string>;

// Whether programs for `triple` run on this machine
[[nodiscard]] auto is_native_target(const llvm::Triple& triple) -> bool;

} // namespace ghoti::codegen
