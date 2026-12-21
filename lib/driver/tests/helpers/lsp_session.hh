#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "support/subprocess.hh"

namespace ghoti::tests {

// A `ghoti lsp` child process a test drives through the server's real message loop.
// - Requests are answered in order and publishes are keptso diagnostics can be read afterwards
// - Document text may hold `$name` markers, which are removed and remembered as positions
//   - e.g. `let x = b.$cursor`
//   - e.g. `${name}` marks the start of a word, as in `${call}add(1)`
class lsp_session {
  public:
    struct options {
        std::string debounce_ms{"0"};
        // The client's `capabilities` in `initialize`
        lsp::json capabilities = lsp::json::object();
        // The `initializationOptions` in `initialize`, sent when set
        lsp::json initialization_options{};
        // The `ghoti` settings `workspace/configuration` answers with, when set
        lsp::json configuration{};
        // A folder the client opens as its workspace
        stdx::option<std::filesystem::path> workspace{};
        // False to drive `initialize` from the test
        bool initialize{true};
        // The server to run, when not the `ghoti` beside the tests
        stdx::option<std::filesystem::path> binary{};
        // More arguments for `ghoti lsp`
        std::vector<std::string> arguments{};
    };

  public:
    lsp_session();
    explicit lsp_session(options opts);
    lsp_session(const lsp_session&)                    = delete;
    auto operator=(const lsp_session&) -> lsp_session& = delete;
    // Shuts the server down if the test didn't
    ~lsp_session();

    // The URI the server reports for a document named `name` that exists only in the editor
    [[nodiscard]] static auto document_uri(std::string_view name) -> std::string;

    // Opens `uri` holding `marked_text` without its markers, waiting for its first diagnostics
    auto open(std::string_view uri, std::string_view marked_text) -> void;
    // Opens `uri` without waiting for anything, as for a client no diagnostics are pushed to
    auto send_open(std::string_view uri, std::string_view marked_text) -> void;
    // Replaces the whole text of `uri`, waiting for the diagnostics of the new text
    auto change(std::string_view uri, std::string_view marked_text) -> void;
    // Replaces the whole text of `uri` without waiting for anything
    auto send_change(std::string_view uri, std::string_view marked_text) -> void;
    // Marks the diagnostics published for `uri` so far as old, for `await_diagnostics`
    auto expect_diagnostics(std::string_view uri) -> void;
    // Reads messages until `uri`'s diagnostics have been published since its last open or change
    auto await_diagnostics(std::string_view uri) -> void;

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
    // Sends a request without waiting for its answer, returning its id
    [[nodiscard]] auto send_request(std::string_view method, lsp::json params) -> i64;
    // Reads until `id` responds, buffering other responses and failing on duplicates
    [[nodiscard]] auto await_response(i64 id) -> lsp::json;
    // Whether the response to `id` has been read
    [[nodiscard]] auto has_response(i64 id) const -> bool;

    // The diagnostics last published for `uri`
    [[nodiscard]] auto diagnostics(std::string_view uri) const -> lsp::json;
    // The document version `uri`'s diagnostics were last published for, if they named one
    [[nodiscard]] auto published_version(std::string_view uri) const -> stdx::option<i64>;
    // How many times `uri`'s diagnostics have been published
    [[nodiscard]] auto publications(std::string_view uri) const -> usize;
    // The `params` of every notification the server sent with `method`, in order
    [[nodiscard]] auto notifications(std::string_view method) const -> std::vector<lsp::json>;
    // The last notification with `method`, reading messages until there is one
    auto await_notification(std::string_view method) -> lsp::json;
    // The method of every request the server sent, in order
    [[nodiscard]] auto server_requests() const -> const std::vector<std::string>& {
        return server_requests_;
    }
    // The `kind` of every `$/progress` the server sent, in order
    [[nodiscard]] auto progress() const -> const std::vector<std::string>& { return progress_; }

    // The most physical memory the server has held at once, in bytes, while it runs
    [[nodiscard]] auto peak_memory_bytes() const -> stdx::option<u64> {
        return proc_->peak_memory_bytes();
    }
    // The memory the server holds now, in bytes
    [[nodiscard]] auto memory_bytes() const -> stdx::option<u64> { return proc_->memory_bytes(); }

    // What `workspace/configuration` answers with from here on
    auto set_configuration(lsp::json configuration) -> void {
        configuration_ = std::move(configuration);
    }

    // The end of what the server wrote to its stderr, its log
    [[nodiscard]] auto server_log() const -> std::string;

    // Sends `shutdown` and `exit`, returning the server's exit code
    auto shut_down() -> stdx::option<u32>;

  private:
    auto send(const lsp::json& message) -> void;
    auto keep(const lsp::json& notification) -> void;
    // `marked_text` with its markers removed, recording each one's position
    [[nodiscard]] auto unmark(std::string_view marked_text) -> std::string;
    // The next message from the server, failing with its log if it closed its output
    [[nodiscard]] auto read_next() -> lsp::json;

  private:
    stdx::box<piped_process>                             proc_;
    i64                                                  next_id_{1};
    ankerl::unordered_dense::map<std::string, i64>       versions_;
    ankerl::unordered_dense::map<std::string, lsp::json> markers_;
    ankerl::unordered_dense::map<std::string, lsp::json> diagnostics_;
    // Responses read while awaiting another, and the ids of every response read
    ankerl::unordered_dense::map<i64, lsp::json>   responses_;
    ankerl::unordered_dense::set<i64>              answered_;
    std::vector<std::string>                       progress_;
    std::vector<std::string>                       server_requests_;
    ankerl::unordered_dense::map<std::string, i64> published_versions_;
    // How many times each document's diagnostics were published
    ankerl::unordered_dense::map<std::string, usize> published_;
    // The count when each document's diagnostics' text last changed
    ankerl::unordered_dense::map<std::string, usize> awaited_;
    bool                                             shut_down_{false};
    // Read as the server writes it, since a full stderr pipe would stop the server mid-session
    mutable std::mutex                             stderr_mutex_;
    std::string                                    stderr_tail_;
    std::jthread                                   stderr_reader_;
    lsp::json                                      configuration_;
    std::vector<std::pair<std::string, lsp::json>> notifications_;
};

} // namespace ghoti::tests
