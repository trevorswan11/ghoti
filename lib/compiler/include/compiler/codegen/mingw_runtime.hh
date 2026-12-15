#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::codegen {

// Whether a link brings a C runtime of its own
enum class c_runtime : u8 {
    // The MinGW runtime on windows-gnu when an archive the link names needs it
    DETECT,
    NONE,
    MINGW,
};

[[nodiscard]] auto c_runtime_name(c_runtime runtime) noexcept -> std::string_view;
[[nodiscard]] auto parse_c_runtime(std::string_view name) noexcept -> stdx::option<c_runtime>;

// A MinGW lib directory for one machine: its startup objects and the archives gcc links
struct mingw_runtime {
    std::filesystem::path dir;
    // The C library gcc links by default, which a ucrt toolchain points at ucrt
    std::string c_library{"msvcrt"};

    // The startup object an executable or a DLL begins with
    [[nodiscard]] auto startup_object(bool is_dylib) const -> std::filesystem::path;
    // The libraries gcc links after a program's own, those of them `dir` has
    [[nodiscard]] auto libraries() const -> std::vector<std::string>;
};

// Whether `dir` is a MinGW lib directory whose objects are for `triple`'s machine
[[nodiscard]] auto is_mingw_runtime_dir(const std::filesystem::path& dir,
                                        const llvm::Triple&          triple) -> bool;

// The runtime in `dir`, when it is a MinGW lib directory for `triple`
[[nodiscard]] auto mingw_runtime_in(const std::filesystem::path& dir, const llvm::Triple& triple)
    -> stdx::option<mingw_runtime>;

// The runtime that ships with ghoti for `triple`, in `lib/libc/mingw/<arch>`
[[nodiscard]] auto shipped_mingw_runtime(const llvm::Triple& triple) -> stdx::option<mingw_runtime>;

// An archive the link names that calls into the runtime, and one name it calls
struct runtime_need {
    std::filesystem::path archive;
    std::string           symbol;
};

// The first archive among `inputs` and the `-l` names in `libraries` (found in `search_dirs`)
// with an undefined symbol `runtime` defines
[[nodiscard]] auto find_runtime_need(const mingw_runtime&                   runtime,
                                     gsl::span<const std::filesystem::path> inputs,
                                     gsl::span<const std::string>           libraries,
                                     gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<runtime_need>;

// The archive `-l<library>` names in `search_dirs`, as the MinGW linker searches for one
[[nodiscard]] auto find_library_archive(std::string_view                       library,
                                        gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<std::filesystem::path>;

} // namespace ghoti::codegen
