#pragma once

#include <filesystem>
#include <random>
#include <string>
#include <string_view>

#include "helpers/fuzz.hh"

namespace ghoti::tests::fuzz {

// A language server session as framed JSON-RPC messages: initialize, open `program` as `uri`, then
// random edits, requests, cancels and reopenings, then shutdown and exit. Positions are sometimes
// past the text on purpose
[[nodiscard]] auto lsp_script(std::string_view     program,
                              std::string_view     uri,
                              const fragment_pool& pool,
                              std::mt19937_64&     rng) -> std::string;

// Feeds a script to `ghoti lsp` as its stdin. A failing script stays in the cases dir as
// `<name>.lsp`, next to its log
[[nodiscard]] auto run_lsp(const harness& h, std::string_view name, std::string_view script)
    -> outcome;

// The file URI a session opens its program at, under the work dir
[[nodiscard]] auto session_uri(const harness& h, std::string_view name) -> std::string;

} // namespace ghoti::tests::fuzz
