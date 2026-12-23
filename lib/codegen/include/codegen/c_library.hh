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
    // Whether nothing the link names holds the library, so an ELF link has to name it
    bool names_library{false};
};

// The choice for a link of `linker_opts`'s inputs and libraries, before or after code is compiled
[[nodiscard]] auto choose_c_library(const llvm::Triple&         triple,
                                    const extra_linker_options& linker_opts)
    -> stdx::result<c_library_choice, diagnostic>;
[[nodiscard]] auto choose_c_library(const target::target_options& target_opts,
                                    const extra_linker_options&   linker_opts)
    -> stdx::result<c_library_choice, diagnostic>;

} // namespace ghoti::codegen
