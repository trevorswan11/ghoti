#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "analysis_config.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/lsp/diagnostic_reports.hh"
#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/regions.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/server_log.hh"
#include "driver/cmd/lsp/settings.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// A request the request pool answered, for the loop to send unless it was cancelled meanwhile
struct finished_request {
    json                 message;
    request_result<json> result;
};

// Server loop wait sources: client messages, finished worker analyses, or pool replies
using server_event = stdx::variant<inbound_message, stdx::rc<analysis_snapshot>, finished_request>;

// A request's result, error, or none for a notification or a request answered later
using reply = stdx::option<request_result<json>>;

} // namespace ghoti::lsp

namespace ghoti::cmd {

// A JSON-RPC/LSP server over stdio
//
// https://www.jsonrpc.org/specification
class lsp_server final : public command {
  public:
    static constexpr auto KIND{command_kind::LSP_SERVER};

  public:
    // `defaults` are what `ghoti lsp`'s flags say, which the editor's settings override
    explicit lsp_server(
        std::ostream&                       error_stream      = std::cerr,
        std::chrono::milliseconds           debounce_interval = lsp::DEFAULT_DEBOUNCE_INTERVAL,
        lsp::server_settings                defaults          = {},
        stdx::option<std::filesystem::path> log_file          = stdx::none) noexcept
        : command{error_stream}, debounce_interval_{debounce_interval},
          defaults_{std::move(defaults)}, settings_{defaults_}, log_file_{std::move(log_file)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

  private:
    // Everything one run owns: the event queue, the editor state, and the analysis worker
    struct state;

    // Open documents' versions, keyed by canonical path
    using document_versions = ankerl::unordered_dense::map<std::string, i64>;

    // The analysis of the whole workspace a client is shown progress for
    struct progress_report {
        std::string token;
        // Whether the client created the token and was told the work began
        bool begun{false};
    };

    // A query waiting on an analysis at least as new as the revision it arrived at
    struct parked_query {
        lsp::json message;
        u64       revision;
    };

    // One replacement of a span's text
    struct text_replacement {
        located_span at;
        std::string  text;
    };

    // Each open document's last whole semantic tokens, which a delta request edits
    struct semantic_result {
        std::string      id;
        std::vector<u32> data;
    };

  private:
    // Handles events in order, answering in-batch cancelled requests unrun; false on `exit`
    auto handle_batch(std::vector<lsp::server_event> batch, state& server) -> bool;

    // Runs `handler` and sends what it replies
    auto guarded(lsp::json_view message, const std::function<lsp::reply()>& handler) -> void;
    // Answers a request with `result`. A notification has no answer, so its error is logged
    auto respond(lsp::json_view message, lsp::request_result<lsp::json> result) -> void;

    // Dispatches one already-parsed message other than `exit`
    auto handle_message(lsp::json_view message, state& server) -> lsp::reply;
    auto handle_initialize(lsp::json_view message) -> lsp::request_result<lsp::json>;
    auto handle_initialized(state& server) -> void;
    auto handle_shutdown() -> lsp::request_result<lsp::json>;
    auto handle_did_open(lsp::json_view message, state& server) -> lsp::request_result<void>;
    auto handle_did_change(lsp::json_view message, state& server) -> lsp::request_result<void>;
    auto handle_did_close(lsp::json_view message, state& server) -> lsp::request_result<void>;
    auto handle_cancel_request(lsp::json_view message) -> void;
    // Files created, changed or deleted on disk outside the editor
    auto handle_watched_files(lsp::json_view message, state& server) -> void;
    // A file's diagnostics when the client asks, unchanged when it names the id they have
    auto handle_document_diagnostic(lsp::json_view message) -> lsp::request_result<lsp::json>;
    // Every file's, held until some differ from the ids the client names
    auto handle_workspace_diagnostic(lsp::json_view message) -> lsp::reply;
    // Handles the client's answer to a request the server sent, the creation of a progress token
    auto handle_client_response(lsp::json_view message, state& server) -> void;
    auto handle_did_change_configuration(lsp::json_view message, state& server) -> void;
    auto handle_workspace_folders(lsp::json_view message, state& server) -> void;
    // When the analysis underway runs out of time, if one is underway and timed
    [[nodiscard]] auto watchdog_due(state& server) const
        -> stdx::option<std::chrono::steady_clock::time_point>;
    // Cancels an analysis that ran too long and answers what waited on it
    auto stop_runaway(state& server) -> void;
    // Finds the workspace's files again, telling the user when the file cap leaves some out
    auto scan_workspace(state& server) -> void;
    // Tells the user once per configuration when std or a library module can't be found
    auto check_libraries() -> void;
    // Adds the workspace's package to the configured analysis, `current` itself when it's the same
    auto load_packages(const stdx::rc<const lsp::analysis_config>& current) -> void;
    // Reads the workspace's package again, analyzing again when that changed anything
    auto reload_packages(state& server) -> void;
    auto log(lsp::message_type type, std::string_view text) -> void;
    // Where a relative path in the settings is read from: the first workspace folder
    [[nodiscard]] auto workspace_root() const -> std::filesystem::path;
    // Asks the client for the `ghoti` section of its settings
    auto request_configuration() -> void;
    // Settings read over the defaults and `initializationOptions` from `configured`
    auto apply_settings(lsp::json_view configured, state& server) -> void;
    // Starts progress if `installed` covers only open docs; ends once full analysis finishes
    auto report_progress(const lsp::analysis_snapshot& installed) -> void;
    auto code_actions_for(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    // The `changes` of a workspace edit as `documentChanges` naming each document's version
    [[nodiscard]] auto versioned_edit(lsp::json_view changes) const -> lsp::json;
    auto               handle_code_action(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    auto handle_formatting(lsp::json_view message, state& server) -> lsp::reply;
    auto handle_syntax_ranges(lsp::json_view message, state& server) -> lsp::reply;

    // Answers `message` with `work`'s result once the request pool has run it
    auto answer_later(lsp::json_view                                  message,
                      state&                                          server,
                      std::function<lsp::request_result<lsp::json>()> work) -> lsp::reply;
    // Sends what the request pool answered, unless the request was cancelled meanwhile
    auto handle_finished_request(lsp::finished_request finished) -> void;

    // Answers a query from `snap`, which covers the text the query was asked about
    auto answer_query(lsp::json_view                          message,
                      const stdx::rc<lsp::analysis_snapshot>& snap,
                      state&                                  server) -> lsp::reply;
    // Answers from older `snap` if edits avoided query/answer spans; none awaits fresh pas
    auto answer_stale(lsp::json_view                          message,
                      const stdx::rc<lsp::analysis_snapshot>& snap,
                      state&                                  server) -> stdx::option<lsp::reply>;
    auto handle_hover(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    static auto handle_implementation(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    // Definition, declaration and type definition, each as a link when the client takes one
    auto handle_navigation(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    auto handle_inlay_hint(lsp::json_view message, lsp::analysis_snapshot& snap) const
        -> lsp::request_result<lsp::json>;
    static auto handle_code_lens(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    auto handle_semantic_tokens(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    static auto handle_document_link(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    static auto handle_document_highlight(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    auto handle_will_rename_files(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    // The call and type hierarchy requests, prepared at a position or continued from an item
    static auto handle_hierarchy(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;

    // A `WorkspaceEdit` making `replacements`, versioned when the client takes it, every edit
    // annotated with `annotation` for a client to confirm
    auto workspace_edit(lsp::analysis_snapshot&           snap,
                        gsl::span<const text_replacement> replacements,
                        stdx::option<lsp::json>           annotation) -> lsp::json;
    auto handle_document_symbol(lsp::json_view message, lsp::analysis_snapshot& snap) const
        -> lsp::request_result<lsp::json>;
    auto handle_workspace_symbol(lsp::json_view                          message,
                                 const stdx::rc<lsp::analysis_snapshot>& snap,
                                 state&                                  server) -> lsp::reply;
    auto handle_completion(lsp::json_view message, lsp::analysis_snapshot& snap) const
        -> lsp::request_result<lsp::json>;
    auto handle_signature_help(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    static auto handle_references(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    // The region at `target`, none for anything else, or why it can't be renamed
    [[nodiscard]] auto renamed_region(const mod::module_t& module, source_location target) const
        -> lsp::request_result<stdx::option<lsp::region_rename>>;
    auto handle_prepare_rename(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;
    auto handle_rename(lsp::json_view message, lsp::analysis_snapshot& snap)
        -> lsp::request_result<lsp::json>;

    // Whether a rename may edit `path`: an open document or a file in a workspace folder
    [[nodiscard]] auto is_editable(const std::filesystem::path& path) const -> bool;

    // Installs finished worker analysis, publishes diagnostics, and answers eligible queries
    auto handle_finished_analysis(stdx::rc<lsp::analysis_snapshot> snapshot, state& server) -> void;

    // Publishes new `store` items from `revision` with each open doc's analyzed version
    auto publish_pending_diagnostics(lsp::document_store& store, u64 revision) -> void;

    // Drops stale analysis; runs new revision now if queried, else after `debounce_interval_`
    auto note_edit(state& server) -> void;

    // Hands the current revision to the worker unless it is already analyzed or underway
    auto start_analysis(state& server) -> void;

  private:
    bool initialize_received_{false};
    bool shutdown_received_{false};
    // Whether the client takes `documentChanges` in a workspace edit, which carry versions
    bool versioned_edits_{false};
    // The client confirms an edit annotated as needing it
    bool change_annotations_{false};
    bool snippets_{false}; // The client inserts a completion written as a snippet
    bool markdown_hover_{true};
    // Send completion docs as markdown if the client supports it.
    bool markdown_completion_{true};
    // Send signature docs as markdown if the client supports it.
    bool markdown_signature_{true};
    // Send signature parameter labels as `[start, end)` offsets if supported.
    bool label_offsets_{false};
    // Send document outline as a tree if the client supports it.
    bool hierarchical_symbols_{false};
    // Per navigation request, whether the client takes `LocationLink`s
    bool definition_links_{false};
    bool declaration_links_{false};
    bool type_definition_links_{false};
    // Whether the client shows the server's work in progress
    bool                          reports_progress_{false};
    stdx::option<progress_report> progress_;
    u64                           next_progress_{0};
    // Each open document's version, keyed by its canonical path
    document_versions versions_;
    // The versions each analysis underway read, by the revision it analyzes
    ankerl::unordered_dense::map<u64, document_versions> versions_analyzed_;
    // What each file's diagnostics were last published as, by its canonical path
    ankerl::unordered_dense::map<std::string, lsp::json>       published_;
    ankerl::unordered_dense::map<std::string, semantic_result> semantic_results_;
    u64                                                        next_semantic_result_{0};
    // What each file's diagnostics are now, for a client that asks for them
    lsp::diagnostic_reports reports_;
    // The client asks for diagnostics itself, so none are pushed to it
    bool pulls_diagnostics_{false};
    // The client asks again when told its diagnostics are out of date
    bool              refreshes_diagnostics_{false};
    bool              refreshes_inlay_hints_{false};
    stdx::option<u64> inlay_refreshed_revision_;
    // The client answers `workspace/configuration`, and the request it is answering
    bool                      pulls_configuration_{false};
    stdx::option<std::string> configuration_request_;
    // The client reports files changed on disk once asked to watch them
    bool watches_files_{false};
    u64  next_client_request_{0};
    // The `workspace/diagnostic` requests waiting for a diagnostic to change
    std::vector<lsp::json> held_workspace_pulls_;

    std::chrono::milliseconds debounce_interval_;
    // When the debounced analysis is due, if an edit is waiting for one
    stdx::option<std::chrono::steady_clock::time_point> rebuild_due_;
    // The revision the worker is analyzing, unless it was told to stop
    stdx::option<u64>         analyzing_revision_;
    std::vector<parked_query> parked_queries_;
    // The ids of the requests the request pool is answering
    std::vector<lsp::json>              running_;
    std::vector<std::filesystem::path>  workspace_roots_;
    lsp::server_settings                defaults_;
    lsp::json                           initialization_options_;
    lsp::server_settings                settings_;
    stdx::option<std::filesystem::path> log_file_;
    stdx::option<lsp::server_log&>      log_;
    // The analysis as the settings give it, before the workspace's package is added
    stdx::rc<const lsp::analysis_config> configured_{settings_.analysis};
    // What the user was last told is wrong with the workspace's manifest
    std::string package_problems_;
    // The configuration whose missing libraries the user was last told about
    stdx::rc<const lsp::analysis_config> libraries_checked_;
    // When the worker was given the revision it's analyzing
    std::chrono::steady_clock::time_point analysis_started_;
    // The revision the watchdog stopped, not analyzed again until an edit makes a new one
    stdx::option<u64> abandoned_revision_;
};

} // namespace ghoti::cmd
