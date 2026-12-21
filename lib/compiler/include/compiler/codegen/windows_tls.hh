#pragma once

#include <filesystem>

#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"

namespace llvm { class Module; } // namespace llvm

namespace ghoti::codegen {

// Gives a Windows `module` with thread-locals its own TLS directory, for another linker to take
auto add_windows_tls_directory(llvm::Module& module) -> void;

// An archive in `dir` holding the TLS directory a C runtime's `tlssup` would give a program
[[nodiscard]] auto write_windows_tls_archive(const target::target_options& target_opts,
                                             const std::filesystem::path&  dir)
    -> stdx::result<std::filesystem::path, diagnostic>;

} // namespace ghoti::codegen
