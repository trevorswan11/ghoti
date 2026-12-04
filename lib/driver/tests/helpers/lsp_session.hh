#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "support/subprocess.hh"

namespace ghoti::tests {

// A `ghoti lsp` child process a test drives through the server's real message loop. Requests are
// answered in order: whatever the server publishes before a response is kept, so diagnostics can
// be read afterwards. Document text may hold `$name` markers, which are removed and remembered as
// positions, as in `let x = b.$cursor`; `${name}` marks the start of a word, as in `${call}add(1)`
class lsp_session {
  public:
    struct options {
        std::string debounce_ms{"0"};
        // The client's `capabilities` in `initialize`
        lsp::json capabilities = lsp::json::object();
        // A folder the client opens as its workspace
        stdx::option<std::filesystem::path> workspace{};
        // False to drive `initialize` from the test
        bool initialize{true};
    };

    lsp_session();
    explicit lsp_session(options opts);
    lsp_session(const lsp_session&)                    = delete;
    auto operator=(const lsp_session&) -> lsp_session& = delete;
    // Shuts the server down if the test didn't, asserting nothing, since a failed test may be
    // unwinding
    ~lsp_session();

    // The URI the server reports for a document named `name` that exists only in the editor
    [[nodiscard]] static auto document_uri(std::string_view name) -> std::string;

    // Opens `uri` holding `marked_text` without its markers, waiting for its first diagnostics
    auto open(std::string_view uri, std::string_view marked_text) -> void;
    // Replaces the whole text of `uri`, waiting for the diagnostics of the new text
    auto change(std::string_view uri, std::string_view marked_text) -> void;

    // The position of `$marker` in the last text holding it, as an LSP `Position`
    [[nodiscard]] auto position(std::string_view marker) const -> lsp::json;
    // The `uri` and `position` a `TextDocumentPositionParams` request names, plus `extra`
    [[nodiscard]] auto at(std::string_view uri,
                          std::string_view marker,
                          lsp::json        extra = lsp::json::object()) const -> lsp::json;

    // The whole response message to a request
    [[nodiscard]] auto request(std::string_view method, lsp::json params) -> lsp::json;
    // A request with no `params`, before `initialize` or after `shutdown` for instance
    [[nodiscard]] auto request(std::string_view method) -> lsp::json;
    auto               notify(std::string_view method, lsp::json params) -> void;

    // The diagnostics last published for `uri`
    [[nodiscard]] auto diagnostics(std::string_view uri) const -> lsp::json;

    // Sends `shutdown` and `exit`, returning the server's exit code
    auto shut_down() -> stdx::option<u32>;

  private:
    auto send(const lsp::json& message) -> void;
    // Reads messages until the response to `id`, keeping the notifications before it
    [[nodiscard]] auto await_response(i64 id) -> lsp::json;
    // Reads messages until `uri`'s diagnostics are published
    auto await_diagnostics(std::string_view uri) -> void;
    auto keep(const lsp::json& notification) -> void;
    // `marked_text` with its markers removed, recording each one's position
    [[nodiscard]] auto unmark(std::string_view marked_text) -> std::string;

  private:
    stdx::box<piped_process>                             proc_;
    i64                                                  next_id_{1};
    ankerl::unordered_dense::map<std::string, i64>       versions_;
    ankerl::unordered_dense::map<std::string, lsp::json> markers_;
    ankerl::unordered_dense::map<std::string, lsp::json> diagnostics_;
    bool                                                 shut_down_{false};
};

} // namespace ghoti::tests
