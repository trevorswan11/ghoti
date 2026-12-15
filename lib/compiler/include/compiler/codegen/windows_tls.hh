#pragma once

#include <filesystem>

#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/target.hh"

namespace ghoti::codegen {

// Writes into `dir` an archive whose one member is the TLS directory a Windows C runtime's
// `tlssup` gives a program: `_tls_used`, `_tls_index` and the `.tls` bounds. A link with no C
// runtime takes it, and only a reference to `_tls_index` pulls the member in
[[nodiscard]] auto write_windows_tls_archive(const target_options&        target_opts,
                                             const std::filesystem::path& dir)
    -> stdx::result<std::filesystem::path, diagnostic>;

} // namespace ghoti::codegen
