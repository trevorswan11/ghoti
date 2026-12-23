#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>

#include "codegen/error.hh"
#include "codegen/linker.hh"
#include "codegen/mingw_runtime.hh"
#include "target/options.hh"

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::codegen {

// The DLL Windows keeps the C library in
inline constexpr std::string_view WINDOWS_C_RUNTIME{"ucrtbase"};

// What `objects` call that the Windows C runtime supplies, as imports of it
[[nodiscard]] auto c_runtime_imports(const llvm::Triple&                    triple,
                                     gsl::span<const std::filesystem::path> objects)
    -> std::vector<library_import>;

// The MinGW runtime a windows-gnu link brings: as asked, or on `DETECT` when an archive needs it
[[nodiscard]] auto resolve_mingw_runtime(const llvm::Triple&         triple,
                                         const extra_linker_options& linker_opts)
    -> stdx::result<stdx::option<mingw_runtime>, diagnostic>;

// Whether a link brings its target's C library, which `@cfg (link_libc)` reports
struct c_library_choice {
    bool linked{false};
    // What brings the library, or what would have had `--c-runtime none` not set it aside
    stdx::option<std::string> reason{};
    // Whether nothing the link names is the library itself, so an ELF link has to name it
    bool names_library{false};
};

// A folder that holds an ELF target's C library with the objects a program starts through
struct elf_c_library {
    std::filesystem::path dir;
    // Whether the library is a shared object there, which a link takes over the archive
    bool shared{true};

    // What goes ahead of a program's own objects, and what goes after its last
    [[nodiscard]] auto start_objects() const -> std::vector<std::filesystem::path>;
    [[nodiscard]] auto end_object() const -> std::filesystem::path;
};

// The library in `dir`, when it holds one with start objects for `triple`'s machine
[[nodiscard]] auto elf_c_library_in(const std::filesystem::path& dir, const llvm::Triple& triple)
    -> stdx::option<elf_c_library>;

// The C library a link for `triple` uses: the named folder's, a `-L` folder's, or this machine's
[[nodiscard]] auto find_elf_c_library(const llvm::Triple&         triple,
                                      const extra_linker_options& linker_opts)
    -> stdx::result<elf_c_library, diagnostic>;

// The choice for a link of `linker_opts`'s inputs and libraries, before or after code is compiled
[[nodiscard]] auto choose_c_library(const llvm::Triple&         triple,
                                    const extra_linker_options& linker_opts)
    -> stdx::result<c_library_choice, diagnostic>;
[[nodiscard]] auto choose_c_library(const target::target_options& target_opts,
                                    const extra_linker_options&   linker_opts)
    -> stdx::result<c_library_choice, diagnostic>;

} // namespace ghoti::codegen
