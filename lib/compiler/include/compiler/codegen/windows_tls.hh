#pragma once

#include <filesystem>

#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/target.hh"

namespace ghoti::codegen {

// An archive in `dir` holding the TLS directory a C runtime's `tlssup` would give a program
[[nodiscard]] auto write_windows_tls_archive(const target_options&        target_opts,
                                             const std::filesystem::path& dir)
    -> stdx::result<std::filesystem::path, diagnostic>;

} // namespace ghoti::codegen
