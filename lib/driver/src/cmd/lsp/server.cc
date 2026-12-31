#include "driver/cmd/lsp/server.hh"
#include "driver/cmd/lsp/regions.hh"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/statement.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/lsp/builtin_file.hh"
#include "driver/cmd/lsp/cfg_hints.hh"
#include "driver/cmd/lsp/code_actions.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/event_queue.hh"
#include "driver/cmd/lsp/file_renames.hh"
#include "driver/cmd/lsp/formatting.hh"
#include "driver/cmd/lsp/hierarchy.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/import_completion.hh"
#include "driver/cmd/lsp/inlay_hints.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/line_mapping.hh"
#include "driver/cmd/lsp/member_completion.hh"
#include "driver/cmd/lsp/navigation.hh"
#include "driver/cmd/lsp/occurrences.hh"
#include "driver/cmd/lsp/packages.hh"
#include "driver/cmd/lsp/refactors.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/request_pool.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/semantic_tokens.hh"
#include "driver/cmd/lsp/server_log.hh"
#include "driver/cmd/lsp/signature_help.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "driver/cmd/lsp/source_actions.hh"
#include "driver/cmd/lsp/syntax_ranges.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "driver/cmd/lsp/worker.hh"
#include "driver/cmd/lsp/workspace_scan.hh"
#include "driver/platform/win32.hh"
#include "ghoti/config.h"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "module/stdlib.hh"
#include "support/diagnostic.hh"
#include "support/env.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"

namespace ghoti::cmd {

namespace {

// The command a code lens names, which only says what the lens counted
constexpr std::string_view SHOW_REFERENCES{"ghoti.showReferences"};

auto make_response(lsp::json id, lsp::json result) -> lsp::json {
    return {
        {"jsonrpc", "2.0"},
        {"id", std::move(id)},
        {"result", std::move(result)},
    };
}

auto make_error_response(lsp::json id, lsp::error_code code, std::string_view message)
    -> lsp::json {
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {
            "error",
            {
                {"code", code},
                {"message", message},
            },
        },
    };
}

auto make_notification(std::string_view method, lsp::json params) -> lsp::json {
    return {
        {"jsonrpc", "2.0"},
        {"method", method},
        {"params", std::move(params)},
    };
}

// A request the server answers with an error of its own rather than a method's
auto refuse(lsp::error_code code, std::string message) -> lsp::reply {
    return lsp::request_result<lsp::json>{
        stdx::make_err<lsp::request_error>(code, std::move(message))};
}

// A notification is never answered, though an error in it is still logged
auto unanswered(lsp::request_result<void> result) -> lsp::reply {
    if (!result) { return lsp::request_result<lsp::json>{stdx::err{std::move(result.error())}}; }
    return stdx::none;
}

// The source a location in another file is measured against
auto source_at(lsp::analysis_snapshot& snap, const std::filesystem::path& path)
    -> const source_file& {
    return snap.source_of(path).value_or(lsp::empty_source());
}

// UTF-8 when the client offers it, since compiler locations already count bytes
auto negotiate_position_encoding(lsp::json_view params) -> lsp::position_encoding {
    for (const auto encoding :
         params.member("capabilities").member("general").member("positionEncodings")) {
        if (encoding == "utf-8") { return lsp::position_encoding::UTF8; }
    }
    return lsp::position_encoding::UTF16;
}

// The id of a request, absent for a notification
auto request_id(lsp::json_view message) -> stdx::option<lsp::json> {
    if (!message.contains("id") || !message.contains("method")) { return stdx::none; }
    return lsp::json{message.member("id")};
}

// Requests that lead from a name to a declaration
auto is_navigation(std::string_view method) -> bool {
    return method == "textDocument/definition" || method == "textDocument/declaration" ||
           method == "textDocument/typeDefinition";
}

// Requests of the call and type hierarchies
auto is_hierarchy(std::string_view method) -> bool {
    return method == "textDocument/prepareCallHierarchy" ||
           method == "callHierarchy/incomingCalls" || method == "callHierarchy/outgoingCalls" ||
           method == "textDocument/prepareTypeHierarchy" || method == "typeHierarchy/supertypes" ||
           method == "typeHierarchy/subtypes";
}

// Requests answered from an analysis, which must cover the text as it was when they arrived
auto is_analysis_query(std::string_view method) -> bool {
    return method == "textDocument/hover" || is_navigation(method) ||
           method == "textDocument/documentLink" || method == "textDocument/documentHighlight" ||
           method == "textDocument/documentSymbol" || method == "workspace/symbol" ||
           method == "textDocument/completion" || method == "textDocument/references" ||
           method == "textDocument/rename" || method == "textDocument/prepareRename" ||
           method == "textDocument/signatureHelp" || method == "textDocument/implementation" ||
           method == "workspace/willRenameFiles" || is_hierarchy(method) ||
           method == "textDocument/diagnostic" || method == "workspace/diagnostic" ||
           method == "textDocument/codeAction" || method == "textDocument/inlayHint" ||
           method == "textDocument/codeLens" || method.starts_with("textDocument/semanticTokens/");
}

// Requests that have to see every use of a symbol, which only a complete analysis finds
auto needs_complete(std::string_view method) -> bool {
    return method == "textDocument/references" || method == "textDocument/prepareRename" ||
           method == "textDocument/rename" || method == "workspace/symbol" ||
           method == "textDocument/implementation" || method == "workspace/willRenameFiles" ||
           method == "callHierarchy/incomingCalls" || method == "typeHierarchy/supertypes" ||
           method == "typeHierarchy/subtypes" || method == "workspace/diagnostic" ||
           method == "textDocument/codeLens";
}

// The client's answer to a request the server sent it
auto is_response(lsp::json_view message) -> bool {
    return !message.contains("method") && message.contains("id") &&
           (message.contains("result") || message.contains("error"));
}

auto write_cancelled(lsp::json_view id) -> void {
    lsp::write_message(
        std::cout,
        make_error_response(id, lsp::error_code::REQUEST_CANCELLED, "request cancelled"));
}

auto is_exit(lsp::json_view message) -> bool { return message.member("method") == "exit"; }

// The ids every `$/cancelRequest` in `batch` names
auto cancelled_request_ids(const std::vector<lsp::server_event>& batch) -> std::vector<lsp::json> {
    std::vector<lsp::json> ids;
    for (const auto& event : batch) {
        const auto message{event.as_opt<lsp::inbound_message>()};
        if (!message || !*message || (*message)->member("method") != "$/cancelRequest") {
            continue;
        }
        if (const auto id{(*message)->member("params").at_opt("id")}) { ids.emplace_back(*id); }
    }
    // The session's own `initialize` and `shutdown` are answered whatever is cancelled
    for (const auto& event : batch) {
        const auto message{event.as_opt<lsp::inbound_message>()};
        if (!message || !*message) { continue; }
        const auto method{(*message)->member("method")};
        if (method != "initialize" && method != "shutdown") { continue; }
        if (const auto id{request_id(**message)}) { std::erase(ids, *id); }
    }
    return ids;
}

// The document a request names, which it must name
auto document_uri(lsp::json_view params) -> lsp::request_result<std::string> {
    if (auto uri{params.member("textDocument").member("uri").get_as_opt<std::string>()}) {
        return std::move(*uri);
    }
    return lsp::invalid_params("textDocument.uri is a string");
}

// A workspace folder's path, canonical as the module paths a rename checks against it are
auto folder_root(lsp::json_view folder) -> stdx::option<std::filesystem::path> {
    const auto uri{folder.member("uri").get_as_opt<std::string>()};
    auto       path{uri ? path_utils::uri_to_path(*uri) : stdx::none};
    if (!path) { return stdx::none; }
    std::error_code ec;
    if (auto canonical{std::filesystem::weakly_canonical(*path, ec)}; !ec) { return canonical; }
    return path;
}

// The file a request's document is, when its URI names a file
auto document_path(lsp::json_view params)
    -> lsp::request_result<stdx::option<std::filesystem::path>> {
    return document_uri(params).transform(
        [](const std::string& uri) { return path_utils::uri_to_path(uri); });
}

// How an open document's version is found again from a module's path, which is canonical
auto document_key(const std::filesystem::path& path) -> std::string {
    // A path found canonical once, as every module's is, isn't opened a component at a time again
    static std::mutex                                                       lock;
    static ankerl::unordered_dense::set<std::filesystem::path::string_type> canonical_paths;
    {
        const std::scoped_lock held{lock};
        if (canonical_paths.contains(path.native())) { return path_utils::display(path); }
    }

    // By spelling: two paths compare equal across separators their keys would differ in
    std::error_code ec;
    const auto      canonical{std::filesystem::weakly_canonical(path, ec)};
    if (!ec && canonical.native() == path.native()) {
        const std::scoped_lock held{lock};
        canonical_paths.emplace(path.native());
    }
    return path_utils::display(ec ? path : canonical);
}

// The module and position a `TextDocumentPositionParams` request asks about
struct query_at {
    gsl::not_null<mod::module_t*> module;
    source_location               target;
};

// Where a request asks about, if the analysis has its document
auto query_target(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<stdx::option<query_at>> {
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    if (!module) { return stdx::none; }
    const auto target{TRY(lsp::source_position(module->source, params.member("position")))};
    return query_at{.module = module.get(), .target = target};
}

// How the lines of `path` moved since `snap` analyzed it, if it did
auto edits_since(const std::filesystem::path& path,
                 lsp::analysis_snapshot&      snap,
                 lsp::document_store&         store) -> stdx::option<lsp::line_mapping> {
    const auto before{snap.source_of(path)};
    if (!before) { return stdx::none; }
    const auto after{store.text_of(path)};
    if (!after) { return stdx::none; }
    return lsp::line_mapping::between(std::string_view{*before}, *after);
}

// Shifts the ranges at `ranges` in `value` across the edits made since `snap` to the file `uri`
auto shift_ranges(lsp::json&                              value,
                  stdx::option<std::string>               uri,
                  std::initializer_list<std::string_view> ranges,
                  lsp::analysis_snapshot&                 snap,
                  lsp::document_store&                    store) -> bool {
    const auto path{uri ? path_utils::uri_to_path(*uri) : stdx::none};
    const auto mapping{path ? edits_since(*path, snap, store) : stdx::none};
    if (!mapping || mapping->is_identity()) { return true; }

    for (const auto range : ranges) {
        for (const std::string_view end : {"/start/line", "/end/line"}) {
            const auto pointer{fmt::format("{}{}", range, end)};
            const auto found{value.at_pointer_opt(pointer)};
            const auto line{found ? found->get_as_opt<usize>() : stdx::none};
            const auto moved{line ? mapping->to_after(*line) : stdx::none};
            if (!moved || !value.set_at(pointer, *moved)) { return false; }
        }
    }
    return true;
}

// Shifts a `Location`, or each `LocationLink` and its origin in the file `asked` names
auto relocated(lsp::json               reply,
               std::string_view        asked,
               lsp::analysis_snapshot& snap,
               lsp::document_store&    store) -> stdx::option<lsp::json> {
    if (!reply.is_array()) {
        const auto uri{reply["uri"].get_as_opt<std::string>()};
        if (!shift_ranges(reply, uri, {"/range"}, snap, store)) { return stdx::none; }
        return reply;
    }

    auto links = lsp::json::array();
    for (const auto held : reply) {
        auto       link = lsp::json{held};
        const auto uri{link["targetUri"].get_as_opt<std::string>()};
        if (!shift_ranges(link, uri, {"/targetRange", "/targetSelectionRange"}, snap, store) ||
            !shift_ranges(link, std::string{asked}, {"/originSelectionRange"}, snap, store)) {
            return stdx::none;
        }
        links.push_back(std::move(link));
    }
    return links;
}

// Shifts each highlight, all in the file `asked` names, across untouched edits
auto relocated_highlights(const lsp::json&        reply,
                          std::string_view        asked,
                          lsp::analysis_snapshot& snap,
                          lsp::document_store&    store) -> stdx::option<lsp::json> {
    auto out = lsp::json::array();
    for (const auto held : reply) {
        auto highlight = lsp::json{held};
        if (!shift_ranges(highlight, std::string{asked}, {"/range"}, snap, store)) {
            return stdx::none;
        }
        out.push_back(std::move(highlight));
    }
    return out;
}

// Converts locations into a client's, finding each file's URI and source once
class location_writer {
  public:
    explicit location_writer(lsp::analysis_snapshot& snap) noexcept : snap_{snap} {}

    [[nodiscard]] auto operator()(const located_span& loc) -> lsp::json {
        const auto& file{file_of(loc.path)};
        return {
            {"uri", file.uri},
            {"range", lsp::range_of(loc.span, *file.source)},
        };
    }

    [[nodiscard]] auto range_of(const located_span& loc) -> lsp::json {
        return lsp::range_of(loc.span, *file_of(loc.path).source);
    }

    // A `LocationLink` from the name asked about in `asked` to the whole declaration it leads to
    [[nodiscard]] auto link(const lsp::navigation_target& target, const source_file& asked)
        -> lsp::json {
        const auto& file{file_of(target.name.path)};
        return {
            {"originSelectionRange", lsp::range_of(target.origin, asked)},
            {"targetUri", file.uri},
            {"targetRange", lsp::range_of(target.whole.span, *file.source)},
            {"targetSelectionRange", lsp::range_of(target.name.span, *file.source)},
        };
    }

  private:
    struct file {
        std::string                       uri;
        gsl::not_null<const source_file*> source;
    };

    [[nodiscard]] auto file_of(const std::filesystem::path& path) -> const file& {
        if (const auto found{files_.find(path)}; found != files_.end()) { return found->second; }

        // The `builtin` module has no file of its own, so it's shown in a copy of its source
        const auto& manager{snap_.manager()};
        if (manager.has_builtin_module() && manager.builtin_module().path == path) {
            const auto& source{manager.builtin_module().source};
            if (const auto copy{lsp::builtin_module_file(std::string_view{source})}) {
                return files_.try_emplace(path, path_utils::path_to_uri(*copy), &source)
                    .first->second;
            }
        }
        return files_.try_emplace(path, path_utils::path_to_uri(path), &source_at(snap_, path))
            .first->second;
    }

  private:
    lsp::analysis_snapshot&                                   snap_;
    ankerl::unordered_dense::map<std::filesystem::path, file> files_;
};

} // namespace

// Everything one run of the server owns (order important so resources freed correctly)
struct lsp_server::state {
    lsp::event_queue<lsp::server_event> events;
    lsp::document_store                 store;
    lsp::analysis_worker                worker;
    lsp::request_pool                   requests;

    explicit state(std::ostream& error_stream)
        : store{error_stream}, worker{error_stream, [this](stdx::rc<lsp::analysis_snapshot> done) {
                                          events.push(std::move(done));
                                      }} {}
};

auto lsp_server::execute() -> stdx::result<void, clap::error> {
#if GHOTI_WINDOWS
    win32::set_binary_stdio();
#endif
    // Prevent hangs as `std::cin` flushes `std::cout` before each read
    std::cin.tie(nullptr);

    lsp::server_log logged{error_stream_, log_file_};
    log_ = logged;
    state server{logged.stream()};
    // The reader stops on its own after the last message the loop below acts on
    const std::jthread reader{[&] {
        while (true) {
            auto       message{lsp::read_framed_message(std::cin, error_stream_)};
            const auto last{message ? is_exit(*message)
                                    : message.error() != lsp::read_failure::INVALID_JSON};
            server.events.push(std::move(message));
            if (last) { return; }
        }
    }};

    while (true) {
        // Woken for the debounced analysis, or for the watchdog on the one underway
        const auto watchdog{watchdog_due(server)};
        auto       deadline{rebuild_due_};
        if (watchdog && (!deadline || *watchdog < *deadline)) { deadline = watchdog; }
        auto first{deadline ? server.events.pop_until(*deadline)
                            : stdx::option<lsp::server_event>{server.events.pop()}};
        if (!first) {
            if (watchdog && std::chrono::steady_clock::now() >= *watchdog) {
                stop_runaway(server);
            } else {
                start_analysis(server);
            }
            continue;
        }

        std::vector<lsp::server_event> batch;
        batch.emplace_back(std::move(*first));
        while (auto next{server.events.try_pop()}) { batch.emplace_back(std::move(*next)); }
        if (!handle_batch(std::move(batch), server)) { break; }
    }

    // Per the spec, `exit` without a prior `shutdown` should report a non-zero exit code
    if (!shutdown_received_) { return stdx::err{clap::error::UNEXPECTED_ERROR}; }
    return {};
}

auto lsp_server::handle_batch(std::vector<lsp::server_event> batch, state& server) -> bool {
    PROFILE_FUNCTION();
    const auto cancelled_ids{cancelled_request_ids(batch)};
    for (auto& event : batch) {
        if (const auto snapshot{event.as_opt<stdx::rc<lsp::analysis_snapshot>>()}) {
            handle_finished_analysis(std::move(*snapshot), server);
            continue;
        }
        if (const auto finished{event.as_opt<lsp::finished_request>()}) {
            handle_finished_request(std::move(*finished));
            continue;
        }

        auto& message{event.as<lsp::inbound_message>()};
        if (!message) {
            // A body that isn't JSON leaves the stream framed, so the client can keep going
            if (message.error() != lsp::read_failure::INVALID_JSON) { return false; }
            lsp::write_message(
                std::cout,
                make_error_response(nullptr, lsp::error_code::PARSE_ERROR, "parse error"));
            continue;
        }
        if (is_exit(*message)) { return false; }

        if (const auto id{request_id(*message)};
            id && std::ranges::find(cancelled_ids, *id) != cancelled_ids.end()) {
            write_cancelled(*id);
            continue;
        }
        guarded(*message, [&] { return handle_message(*message, server); });
    }
    return true;
}

auto lsp_server::guarded(lsp::json_view message, const std::function<lsp::reply()>& handler)
    -> void {
    try {
        if (auto reply{handler()}) { respond(message, std::move(*reply)); }
    } catch (const std::exception& ex) {
        fmt::println(error_stream_, "lsp: error handling message: {}", ex.what());
        respond(
            message,
            stdx::make_err<lsp::request_error>(lsp::error_code::INTERNAL_ERROR, "internal error"));
    }
}

auto lsp_server::respond(lsp::json_view message, lsp::request_result<lsp::json> result) -> void {
    const auto id{request_id(message)};
    if (!id) {
        if (!result) {
            fmt::println(error_stream_,
                         "lsp: {}: {}",
                         message.value("method", "notification"),
                         result.error().message);
        }
        return;
    }
    if (result) { return lsp::write_message(std::cout, make_response(*id, std::move(*result))); }
    lsp::write_message(std::cout,
                       make_error_response(*id, result.error().code, result.error().message));
}

auto lsp_server::handle_message(lsp::json_view message, state& server) -> lsp::reply {
    if (is_response(message)) {
        handle_client_response(message, server);
        return stdx::none;
    }

    // Anything but a request/notification object is an invalid request
    const auto method_name{message.member("method").get_as_opt<std::string>()};
    if (!method_name) {
        lsp::write_message(std::cout,
                           make_error_response(message.member("id"),
                                               lsp::error_code::INVALID_REQUEST,
                                               "invalid request"));
        return stdx::none;
    }
    const auto& method{*method_name};
    const auto  is_request{message.contains("id")};

    // After `shutdown` only `exit` is expected
    if (shutdown_received_) {
        if (!is_request) { return stdx::none; }
        return refuse(lsp::error_code::INVALID_REQUEST, "the server is shutting down");
    }
    if (!initialize_received_ && method != "initialize") {
        if (!is_request) { return stdx::none; }
        return refuse(lsp::error_code::SERVER_NOT_INITIALIZED, "the server is not initialized");
    }

    if (method == "initialize") { return handle_initialize(message); }
    // A crash on purpose, for the supervisor's tests, when the environment allows it
    if (method == "ghoti/crashForTest" &&
        get_env("GHOTI_LSP_ALLOW_TEST_CRASH").value_or("") == "1") {
        std::_Exit(3);
    }
    if (method == "shutdown") { return handle_shutdown(); }
    if (method == "initialized") {
        handle_initialized(server);
        return stdx::none;
    }
    if (method == "textDocument/didOpen") { return unanswered(handle_did_open(message, server)); }
    if (method == "textDocument/didChange") {
        return unanswered(handle_did_change(message, server));
    }
    if (method == "textDocument/didClose") { return unanswered(handle_did_close(message, server)); }
    if (method == "$/cancelRequest") {
        handle_cancel_request(message);
        return stdx::none;
    }
    if (method == "$/setTrace") {
        if (log_) {
            log_->set_trace(lsp::trace_level_of(message.member("params").value("value", "off")));
        }
        return stdx::none;
    }
    if (method == "workspace/didChangeWorkspaceFolders") {
        handle_workspace_folders(message, server);
        return stdx::none;
    }
    if (method == "workspace/didChangeConfiguration") {
        handle_did_change_configuration(message, server);
        return stdx::none;
    }
    if (method == "workspace/didChangeWatchedFiles") {
        handle_watched_files(message, server);
        return stdx::none;
    }
    // A lens's command only names what it counts, which a client shows itself
    if (method == "workspace/executeCommand") {
        if (message.member("params").value("command", "") != SHOW_REFERENCES) {
            return refuse(lsp::error_code::INVALID_PARAMS, "unknown command");
        }
        return lsp::request_result<lsp::json>{lsp::json{}};
    }
    if (method == "textDocument/formatting" || method == "textDocument/rangeFormatting" ||
        method == "textDocument/onTypeFormatting") {
        return handle_formatting(message, server);
    }
    if (method == "textDocument/foldingRange" || method == "textDocument/selectionRange") {
        return handle_syntax_ranges(message, server);
    }
    // An item is resolved against whatever analysis there is, since its key outlives an edit
    if (method == "completionItem/resolve") {
        const auto item{message.member("params")};
        const auto snapshot{server.store.shared_snapshot()};
        if (!snapshot) { return lsp::request_result<lsp::json>{lsp::json{item}}; }
        return lsp::request_result<lsp::json>{lsp::resolve_completion(
            snapshot->manager(), snapshot->ctx().user_type_names, item, markdown_completion_)};
    }
    if (is_analysis_query(method)) {
        // Answered against the analysis of the text as it is now, once there is one
        const auto snapshot{server.store.shared_snapshot()};
        const auto covered{needs_complete(method) ? server.store.is_complete()
                                                  : server.store.is_current()};
        if (snapshot && covered) { return answer_query(message, snapshot, server); }

        // An older analysis answers when the edits since stayed clear of what the answer reads
        if (auto stale{snapshot ? answer_stale(message, snapshot, server) : stdx::none}) {
            return std::move(*stale);
        }
        // A revision the watchdog gave up on is answered from the last analysis that finished
        if (abandoned_revision_ == server.store.revision()) {
            if (snapshot) { return answer_query(message, snapshot, server); }
            return refuse(lsp::error_code::REQUEST_FAILED, "the analysis ran too long");
        }
        parked_queries_.emplace_back(message, server.store.revision());
        start_analysis(server);
        return stdx::none;
    }
    if (!is_request) { return stdx::none; }
    return refuse(lsp::error_code::METHOD_NOT_FOUND, "method not found");
}

auto lsp_server::answer_query(lsp::json_view                          message,
                              const stdx::rc<lsp::analysis_snapshot>& shared,
                              state&                                  server) -> lsp::reply {
    auto&      snap{*shared};
    const auto method{message.value("method", "")};
    if (method == "textDocument/diagnostic") { return handle_document_diagnostic(message); }
    if (method == "workspace/diagnostic") { return handle_workspace_diagnostic(message); }
    if (method == "textDocument/codeAction") { return handle_code_action(message, snap); }
    if (method == "textDocument/hover") { return handle_hover(message, snap); }
    if (is_navigation(method)) { return handle_navigation(message, snap); }
    if (method == "textDocument/documentLink") { return handle_document_link(message, snap); }
    if (method == "textDocument/inlayHint") { return handle_inlay_hint(message, snap); }
    if (method == "textDocument/codeLens") { return handle_code_lens(message, snap); }
    if (method.starts_with("textDocument/semanticTokens/")) {
        return handle_semantic_tokens(message, snap);
    }
    if (method == "textDocument/signatureHelp") { return handle_signature_help(message, snap); }
    if (method == "textDocument/documentSymbol") { return handle_document_symbol(message, snap); }
    if (method == "workspace/symbol") { return handle_workspace_symbol(message, shared, server); }
    if (method == "textDocument/completion") { return handle_completion(message, snap); }
    if (method == "textDocument/references") { return handle_references(message, snap); }
    if (method == "textDocument/documentHighlight") {
        return handle_document_highlight(message, snap);
    }
    if (method == "textDocument/implementation") { return handle_implementation(message, snap); }
    if (method == "textDocument/prepareRename") { return handle_prepare_rename(message, snap); }
    if (method == "workspace/willRenameFiles") { return handle_will_rename_files(message, snap); }
    if (is_hierarchy(method)) { return handle_hierarchy(message, snap); }
    ASSERT(method == "textDocument/rename", "Only an analysis query is answered from one");
    return handle_rename(message, snap);
}

auto lsp_server::answer_stale(lsp::json_view                          message,
                              const stdx::rc<lsp::analysis_snapshot>& snap,
                              state& server) -> stdx::option<lsp::reply> {
    PROFILE_FUNCTION();
    const auto method{message.value("method", "")};
    const bool positioned{method == "textDocument/hover" || is_navigation(method) ||
                          method == "textDocument/completion" ||
                          method == "textDocument/signatureHelp" ||
                          method == "textDocument/documentHighlight"};
    const bool whole_document{method == "textDocument/documentSymbol" ||
                              method == "textDocument/documentLink"};
    if (!positioned && !whole_document) { return stdx::none; }

    const auto params{message.member("params")};
    const auto path{document_path(params)};
    const auto mapping{path && *path ? edits_since(**path, *snap, server.store) : stdx::none};
    if (!mapping) { return stdx::none; }

    // Symbols and links span the whole document, so they're only answered for one no edit touched
    if (!positioned) {
        if (!mapping->is_identity()) { return stdx::none; }
        return answer_query(message, snap, server);
    }

    const auto line{params.member("position").member("line").get_as_opt<usize>()};
    const auto asked_line{line ? mapping->to_before(*line) : stdx::none};
    if (!asked_line) { return stdx::none; }
    auto asked = lsp::json{message};
    if (!asked.set_at("/params/position/line", *asked_line)) { return stdx::none; }

    auto       reply{answer_query(asked, snap, server)};
    const bool highlights{method == "textDocument/documentHighlight"};
    if ((!is_navigation(method) && !highlights) || !reply || !*reply || (*reply)->is_null()) {
        return reply;
    }

    // What an answer points at in a document edited since moves with the edits, or the query waits
    const auto asked_uri{params.member("textDocument").value("uri", std::string{})};
    auto       moved{highlights ? relocated_highlights(**reply, asked_uri, *snap, server.store)
                                : relocated(std::move(**reply), asked_uri, *snap, server.store)};
    if (!moved) { return stdx::none; }
    return lsp::reply{std::move(*moved)};
}

auto lsp_server::handle_finished_analysis(stdx::rc<lsp::analysis_snapshot> snapshot, state& server)
    -> void {
    PROFILE_FUNCTION();
    const auto revision{snapshot->revision()};
    const auto took{std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - analysis_started_)};
    log(lsp::message_type::INFO,
        fmt::format("analyzed revision {}{} in {} ms",
                    revision,
                    snapshot->complete() ? "" : " (open documents)",
                    took.count()));
    if (auto replaced{server.store.install(std::move(snapshot))}) {
        server.worker.retire(std::move(replaced));
    }
    publish_pending_diagnostics(server.store, revision);

    // Diagnostics go first, so a query waiting on this analysis sees the client already has them
    const auto installed{server.store.shared_snapshot()};
    if (!installed) { return; }
    report_progress(*installed);
    std::erase_if(parked_queries_, [&](const parked_query& query) {
        if (query.revision > installed->revision()) { return false; }
        if (!installed->complete() && needs_complete(query.message.value("method", ""))) {
            return false;
        }
        guarded(query.message, [&] { return answer_query(query.message, installed, server); });
        return true;
    });
    if (!parked_queries_.empty()) { start_analysis(server); }

    // Hints in documents other than the one edited can change with it, so the client asks again
    if (refreshes_inlay_hints_ && installed->complete() && server.store.is_current() &&
        inlay_refreshed_revision_ != installed->revision()) {
        inlay_refreshed_revision_ = installed->revision();
        lsp::write_message(std::cout,
                           lsp::json{
                               {"jsonrpc", "2.0"},
                               {"id", fmt::format("ghoti/request/{}", next_client_request_++)},
                               {"method", "workspace/inlayHint/refresh"},
                           });
    }
}

auto lsp_server::report_progress(const lsp::analysis_snapshot& installed) -> void {
    if (!reports_progress_) { return; }

    // The rest of the workspace is analyzed after the open documents, while the client shows it
    if (!installed.complete() && !progress_) {
        progress_.emplace(fmt::format("ghoti/workspace/{}", next_progress_++));
        lsp::write_message(std::cout,
                           lsp::json{
                               {"jsonrpc", "2.0"},
                               {"id", progress_->token},
                               {"method", "window/workDoneProgress/create"},
                               {"params", {{"token", progress_->token}}},
                           });
        return;
    }
    if (installed.complete() && progress_) {
        if (progress_->begun) {
            lsp::write_message(
                std::cout,
                make_notification("$/progress",
                                  {{"token", progress_->token}, {"value", {{"kind", "end"}}}}));
        }
        progress_ = stdx::none;
    }
}

auto lsp_server::handle_client_response(lsp::json_view message, state& server) -> void {
    // The settings asked for, one object per section
    if (configuration_request_ && message.member("id") == *configuration_request_) {
        configuration_request_.reset();
        const auto sections{message.member("result")};
        if (sections.is_array() && !sections.empty()) { apply_settings(sections[0], server); }
        return;
    }

    // Progress is only reported on a token the client created, and still underway
    if (!progress_ || message.member("id") != progress_->token || message.contains("error")) {
        return;
    }
    progress_->begun = true;
    lsp::write_message(std::cout,
                       make_notification("$/progress",
                                         {
                                             {"token", progress_->token},
                                             {"value",
                                              {
                                                  {"kind", "begin"},
                                                  {"title", "Analyzing the workspace"},
                                                  {"cancellable", false},
                                              }},
                                         }));
}

auto lsp_server::handle_cancel_request(lsp::json_view message) -> void {
    const auto id{message.member("params").at_opt("id")};
    if (!id) { return; }

    // A request already answered has nothing left to cancel
    std::erase_if(parked_queries_, [&](const parked_query& query) {
        if (query.message.member("id") != *id) { return false; }
        write_cancelled(*id);
        return true;
    });

    // A workspace pull held for a change is answered now too
    std::erase_if(held_workspace_pulls_, [&](const lsp::json& held) {
        if (held.member("id") != *id) { return false; }
        write_cancelled(*id);
        return true;
    });

    // One the request pool is still answering is answered now, and its late result dropped
    if (const auto running{std::ranges::find_if(
            running_, [&](const lsp::json& running_id) { return running_id == *id; })};
        running != running_.end()) {
        running_.erase(running);
        write_cancelled(*id);
    }
}

auto lsp_server::answer_later(lsp::json_view                                  message,
                              state&                                          server,
                              std::function<lsp::request_result<lsp::json>()> work) -> lsp::reply {
    running_.emplace_back(message.member("id"));
    server.requests.submit([&server, message = lsp::json{message}, work = std::move(work)] {
        // The pool's own boundary, like the loop's in `guarded`, for code outside the server
        auto result{[&] -> lsp::request_result<lsp::json> {
            try {
                return work();
            } catch (const std::exception&) {
                return stdx::make_err<lsp::request_error>(lsp::error_code::INTERNAL_ERROR,
                                                          "internal error");
            }
        }()};
        server.events.push(lsp::finished_request{.message = message, .result = std::move(result)});
    });
    return stdx::none;
}

auto lsp_server::handle_finished_request(lsp::finished_request finished) -> void {
    // A request cancelled while it ran was already answered
    const auto id{finished.message.member("id")};
    const auto running{std::ranges::find_if(
        running_, [&](const lsp::json& running_id) { return running_id == id; })};
    if (running == running_.end()) { return; }
    running_.erase(running);
    respond(finished.message, std::move(finished.result));
}

auto lsp_server::watchdog_due(state& server) const
    -> stdx::option<std::chrono::steady_clock::time_point> {
    const auto timeout{settings_.analysis_timeout};
    const bool finished{server.store.is_current() && server.store.is_complete()};
    if (timeout.count() == 0 || !analyzing_revision_ || finished) { return stdx::none; }
    return analysis_started_ + timeout;
}

auto lsp_server::stop_runaway(state& server) -> void {
    PROFILE_FUNCTION();
    server.worker.cancel();
    abandoned_revision_ = std::exchange(analyzing_revision_, stdx::none);
    if (log_) {
        log_->show(lsp::message_type::WARNING,
                   fmt::format("Analysis ran past {} s and was stopped. Answers come from the last "
                               "analysis that finished until the next edit. Raise "
                               "`analysisTimeoutSeconds` if this code takes that long.",
                               settings_.analysis_timeout.count()));
    }

    // What waited on it is answered from what there is
    const auto installed{server.store.shared_snapshot()};
    for (auto& query : std::exchange(parked_queries_, {})) {
        if (installed) {
            guarded(query.message, [&] { return answer_query(query.message, installed, server); });
        } else {
            respond(query.message,
                    stdx::make_err<lsp::request_error>(lsp::error_code::REQUEST_FAILED,
                                                       "the analysis ran too long"));
        }
    }
}

auto lsp_server::note_edit(state& server) -> void {
    // Whatever is underway analyzes text the editor no longer has
    server.worker.cancel();
    analyzing_revision_ = stdx::none;
    // A waiting query shouldn't also wait out the debounce
    if (!parked_queries_.empty() || debounce_interval_.count() == 0) {
        start_analysis(server);
    } else {
        rebuild_due_ = std::chrono::steady_clock::now() + debounce_interval_;
    }
}

auto lsp_server::start_analysis(state& server) -> void {
    PROFILE_FUNCTION();
    rebuild_due_ = stdx::none;
    const auto revision{server.store.revision()};
    if (server.store.is_current() || (analyzing_revision_ && *analyzing_revision_ == revision) ||
        abandoned_revision_ == revision) {
        return;
    }
    server.worker.schedule(server.store.inputs());
    analyzing_revision_ = revision;
    analysis_started_   = std::chrono::steady_clock::now();
    versions_analyzed_.insert_or_assign(revision, versions_);
}

auto lsp_server::handle_initialize(lsp::json_view message) -> lsp::request_result<lsp::json> {
    const auto params{message.member("params")};
    initialize_received_ = true;
    reports_progress_ =
        params.member("capabilities").member("window").value("workDoneProgress", false);
    snippets_           = params.member("capabilities")
                              .member("textDocument")
                              .member("completion")
                              .member("completionItem")
                              .value("snippetSupport", false);
    versioned_edits_    = params.member("capabilities")
                              .member("workspace")
                              .member("workspaceEdit")
                              .value("documentChanges", false);
    change_annotations_ = params.member("capabilities")
                              .member("workspace")
                              .member("workspaceEdit")
                              .member("changeAnnotationSupport")
                              .is_object();

    const auto document{params.member("capabilities").member("textDocument")};
    const auto workspace{params.member("capabilities").member("workspace")};
    pulls_diagnostics_     = document.member("diagnostic").is_object();
    refreshes_diagnostics_ = workspace.member("diagnostics").value("refreshSupport", false);
    refreshes_inlay_hints_ = workspace.member("inlayHint").value("refreshSupport", false);
    pulls_configuration_   = workspace.value("configuration", false);
    if (log_) { log_->set_trace(lsp::trace_level_of(params.value("trace", "off"))); }
    watches_files_ = workspace.member("didChangeWatchedFiles").value("dynamicRegistration", false);
    definition_links_      = document.member("definition").value("linkSupport", false);
    declaration_links_     = document.member("declaration").value("linkSupport", false);
    type_definition_links_ = document.member("typeDefinition").value("linkSupport", false);

    // A client that lists the formats it shows and leaves markdown out gets plain text
    const auto takes_markdown{[](lsp::json_view formats) {
        return !formats.is_array() || std::ranges::any_of(formats, [](lsp::json_view format) {
            return format.get_as_opt<std::string>() == "markdown";
        });
    }};
    markdown_completion_ = takes_markdown(
        document.member("completion").member("completionItem").member("documentationFormat"));
    const auto signature{document.member("signatureHelp").member("signatureInformation")};
    markdown_signature_ = takes_markdown(signature.member("documentationFormat"));
    label_offsets_ = signature.member("parameterInformation").value("labelOffsetSupport", false);
    hierarchical_symbols_ =
        document.member("documentSymbol").value("hierarchicalDocumentSymbolSupport", false);

    // A client that lists the hover formats it shows and leaves markdown out gets plain text
    const auto formats{params.member("capabilities")
                           .member("textDocument")
                           .member("hover")
                           .member("contentFormat")};
    markdown_hover_ = !formats.is_array();
    for (const auto format : formats) {
        markdown_hover_ = markdown_hover_ || format.get_as_opt<std::string>() == "markdown";
    }

    workspace_roots_.clear();
    if (const auto folders{params.member("workspaceFolders")};
        folders.is_array() && !folders.empty()) {
        for (const auto folder : folders) {
            if (auto root{folder_root(folder)}) { workspace_roots_.emplace_back(std::move(*root)); }
        }
    } else if (const auto root_uri{params.member("rootUri").get_as_opt<std::string>()}) {
        const lsp::json folder{{"uri", *root_uri}};
        if (auto root{folder_root(folder)}) { workspace_roots_.emplace_back(std::move(*root)); }
    }

    // Settings given at startup, under a `ghoti` key or as the whole object
    const auto options{params.member("initializationOptions")};
    initialization_options_ =
        lsp::json{options.contains("ghoti") ? options.member("ghoti") : options};
    settings_   = defaults_.read(initialization_options_, workspace_root());
    configured_ = settings_.analysis;
    load_packages(configured_);

    const auto encoding{negotiate_position_encoding(params)};
    lsp::set_position_encoding(encoding);
    const lsp::json capabilities{
        {"positionEncoding", lsp::position_encoding_name(encoding)},
        {"textDocumentSync", std::to_underlying(lsp::document_sync_kind::INCREMENTAL)},
        {"hoverProvider", true},
        {"signatureHelpProvider", {{"triggerCharacters", lsp::json::array({"(", ",", "{"})}}},
        {"definitionProvider", true},
        {"declarationProvider", true},
        {"typeDefinitionProvider", true},
        {"documentLinkProvider", {{"resolveProvider", false}}},
        {"implementationProvider", true},
        {"documentSymbolProvider", true},
        {"workspaceSymbolProvider", true},
        {"completionProvider",
         {{"triggerCharacters", lsp::json::array({".", "@", "\"", ":", "'"})},
          {"resolveProvider", true}}},
        {"codeActionProvider",
         {{"codeActionKinds",
           lsp::json::array({"quickfix",
                             "refactor.extract",
                             "refactor.inline",
                             "refactor.rewrite",
                             lsp::ORGANIZE_IMPORTS_KIND,
                             lsp::FIX_ALL_KIND})}}},
        {"referencesProvider", true},
        {"documentHighlightProvider", true},
        {"callHierarchyProvider", true},
        {"typeHierarchyProvider", true},
        {"renameProvider", {{"prepareProvider", true}}},
        {"documentFormattingProvider", true},
        {"documentRangeFormattingProvider", true},
        {"documentOnTypeFormattingProvider", {{"firstTriggerCharacter", "}"}}},
        {"foldingRangeProvider", true},
        {"selectionRangeProvider", true},
        {"inlayHintProvider", true},
        {"codeLensProvider", {{"resolveProvider", false}}},
        {"semanticTokensProvider",
         {{"legend", lsp::semantic_tokens_legend()}, {"range", true}, {"full", {{"delta", true}}}}},
        {"executeCommandProvider", {{"commands", lsp::json::array({SHOW_REFERENCES})}}},
        {"diagnosticProvider",
         {{"identifier", "ghoti"},
          {"interFileDependencies", true},
          {"workspaceDiagnostics", true}}},
        {"workspace",
         {{"workspaceFolders", {{"supported", true}, {"changeNotifications", true}}},
          {"fileOperations",
           {{"willRename",
             {{"filters",
               lsp::json::array(
                   {lsp::json{{"pattern", {{"glob", "**/*.gh"}, {"matches", "file"}}}},
                    lsp::json{{"pattern", {{"glob", "**"}, {"matches", "folder"}}}}})}}}}}}},
    };
    const lsp::json server_info{{"name", "ghoti"}, {"version", GHOTI_VERSION_STR}};
    return lsp::json{
        {"capabilities", capabilities},
        {"serverInfo", server_info},
    };
}

auto lsp_server::handle_initialized(state& server) -> void {
    PROFILE_FUNCTION();
    server.store.configure(settings_.analysis);
    if (pulls_configuration_) { request_configuration(); }
    // A client that watches files only does once it's asked to, after it's initialized
    if (watches_files_) {
        const lsp::json watcher{{"globPattern", "**/*.gh"}};
        const lsp::json registration{
            {"id", "ghoti/watched-files"},
            {"method", "workspace/didChangeWatchedFiles"},
            {"registerOptions", {{"watchers", lsp::json::array({watcher})}}},
        };
        lsp::write_message(std::cout,
                           lsp::json{
                               {"jsonrpc", "2.0"},
                               {"id", fmt::format("ghoti/request/{}", next_client_request_++)},
                               {"method", "client/registerCapability"},
                               {"params", {{"registrations", lsp::json::array({registration})}}},
                           });
    }
    check_libraries();
    if (workspace_roots_.empty()) { return; }
    scan_workspace(server);
    note_edit(server);
}

auto lsp_server::handle_workspace_folders(lsp::json_view message, state& server) -> void {
    const auto event{message.member("params").member("event")};
    for (const auto folder : event.member("removed")) {
        if (const auto root{folder_root(folder)}) { std::erase(workspace_roots_, *root); }
    }
    for (const auto folder : event.member("added")) {
        auto root{folder_root(folder)};
        if (root && !std::ranges::contains(workspace_roots_, *root)) {
            workspace_roots_.emplace_back(std::move(*root));
        }
    }
    scan_workspace(server);
    reload_packages(server);
    note_edit(server);
}

auto lsp_server::scan_workspace(state& server) -> void {
    PROFILE_FUNCTION();
    // One past the cap, to tell a workspace that fills it from one that overflows it
    const auto cap{settings_.workspace_file_cap};
    auto       found{lsp::discover_workspace_files(
        workspace_roots_, settings_.workspace_excludes, cap == 0 ? 0 : cap + 1)};
    if (found.size() > cap) {
        found.resize(cap);
        if (log_) {
            log_->show(lsp::message_type::WARNING,
                       fmt::format("The workspace has more than {} ghoti files, so only {} are "
                                   "analyzed. Raise `workspace.fileCap` or exclude folders with "
                                   "`workspace.exclude`.",
                                   cap,
                                   cap));
        }
    }
    log(lsp::message_type::INFO, fmt::format("workspace scan found {} files", found.size()));
    server.store.replace_known_roots(found);
}

auto lsp_server::check_libraries() -> void {
    if (!log_ || libraries_checked_ == settings_.analysis) { return; }
    libraries_checked_ = settings_.analysis;
    const auto& config{*settings_.analysis};
    const auto  stdlib{config.std_path ? config.std_path : mod::find_stdlib()};
    if (!stdlib || !path_utils::exists(*stdlib)) {
        log_->show(lsp::message_type::ERROR,
                   "ghoti couldn't find its standard library, so imports of std won't resolve. "
                   "Set `stdPath` in the ghoti settings, or the GHOTI_STDLIB environment "
                   "variable.");
    }
    for (const auto& module : config.modules) {
        if (path_utils::exists(module.path)) { continue; }
        log_->show(lsp::message_type::WARNING,
                   fmt::format("The library module '{}' points at '{}', which doesn't exist.",
                               module.name,
                               module.path.string()));
    }
}

auto lsp_server::log(lsp::message_type type, std::string_view text) -> void {
    if (log_) { log_->log(type, text); }
}

auto lsp_server::load_packages(const stdx::rc<const lsp::analysis_config>& current) -> void {
    PROFILE_FUNCTION();
    auto loaded{lsp::with_packages(
        *configured_, workspace_root(), settings_.features, settings_.default_features)};
    if (loaded.problems != package_problems_) {
        package_problems_ = std::move(loaded.problems);
        if (log_ && !package_problems_.empty()) {
            log_->show(lsp::message_type::WARNING,
                       fmt::format("The package's 'ghoti.gh' couldn't be used, so what it depends "
                                   "on won't resolve.\n{}",
                                   package_problems_));
        }
    }
    auto stdlib{loaded.config.std_path ? loaded.config.std_path : mod::find_stdlib()};
    // Workspace folders are canonical, so what is compared with them has to be
    std::error_code ec;
    if (auto real{stdlib ? std::filesystem::weakly_canonical(*stdlib, ec)
                         : std::filesystem::path{}};
        stdlib && !ec) {
        stdlib = std::move(real);
    }
    loaded.config.library_tests =
        stdlib && std::ranges::any_of(workspace_roots_, [&](const auto& root) {
            return path_utils::is_within(*stdlib, root);
        });
    settings_.analysis = loaded.config == *current
                             ? current
                             : stdx::make_rc<const lsp::analysis_config>(loaded.config);
}

auto lsp_server::reload_packages(state& server) -> void {
    const auto previous{settings_.analysis};
    load_packages(previous);
    if (previous == settings_.analysis) { return; }
    server.store.configure(settings_.analysis);
    note_edit(server);
}

auto lsp_server::workspace_root() const -> std::filesystem::path {
    return workspace_roots_.empty() ? std::filesystem::path{} : workspace_roots_.front();
}

auto lsp_server::request_configuration() -> void {
    configuration_request_ = fmt::format("ghoti/request/{}", next_client_request_++);
    const lsp::json item{{"section", "ghoti"}};
    lsp::write_message(std::cout,
                       lsp::json{
                           {"jsonrpc", "2.0"},
                           {"id", *configuration_request_},
                           {"method", "workspace/configuration"},
                           {"params", {{"items", lsp::json::array({item})}}},
                       });
}

auto lsp_server::handle_did_change_configuration(lsp::json_view message, state& server) -> void {
    // Settings pushed with the notification, or asked for again when it only says they changed
    const auto pushed{message.member("params").member("settings").member("ghoti")};
    if (pushed.is_object()) {
        apply_settings(pushed, server);
    } else if (pulls_configuration_) {
        request_configuration();
    }
}

auto lsp_server::apply_settings(lsp::json_view configured, state& server) -> void {
    PROFILE_FUNCTION();
    const auto root{workspace_root()};
    auto       next{defaults_.read(initialization_options_, root).read(configured, root)};
    const auto previous{std::exchange(settings_, std::move(next))};
    configured_ = settings_.analysis;
    load_packages(previous.analysis);

    // A new workspace scan, when what it skips or how far it goes changed
    const bool rescan{previous.workspace_excludes != settings_.workspace_excludes ||
                      previous.workspace_file_cap != settings_.workspace_file_cap};
    if (rescan && !workspace_roots_.empty()) { scan_workspace(server); }
    server.store.configure(settings_.analysis);
    check_libraries();
    if (rescan || !(*previous.analysis == *settings_.analysis)) { note_edit(server); }

    if (previous.inlay_hints != settings_.inlay_hints && refreshes_inlay_hints_) {
        lsp::write_message(std::cout,
                           lsp::json{
                               {"jsonrpc", "2.0"},
                               {"id", fmt::format("ghoti/request/{}", next_client_request_++)},
                               {"method", "workspace/inlayHint/refresh"},
                           });
    }
}

auto lsp_server::handle_shutdown() -> lsp::request_result<lsp::json> {
    shutdown_received_ = true;
    return lsp::json{};
}

auto lsp_server::handle_did_open(lsp::json_view message, state& server)
    -> lsp::request_result<void> {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    if (!path) { return {}; }

    const auto doc{params.member("textDocument")};
    auto       text{doc.member("text").get_as_opt<std::string>()};
    if (!text) { return lsp::invalid_params("textDocument.text is a string"); }
    versions_.insert_or_assign(document_key(*path), doc.value("version", i64{0}));
    server.store.edit(*path, *text);
    note_edit(server);
    return {};
}

auto lsp_server::handle_did_change(lsp::json_view message, state& server)
    -> lsp::request_result<void> {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    const auto changes{params.member("contentChanges")};
    if (!path || changes.empty()) { return {}; }

    const auto text{TRY(
        lsp::apply_content_changes(server.store.text_of(*path).value_or(std::string{}), changes))};
    versions_.insert_or_assign(document_key(*path),
                               params.member("textDocument").value("version", i64{0}));
    server.store.edit(*path, text);
    note_edit(server);
    return {};
}

auto lsp_server::handle_did_close(lsp::json_view message, state& server)
    -> lsp::request_result<void> {
    PROFILE_FUNCTION();
    if (const auto path{TRY(document_path(message.member("params")))}) {
        versions_.erase(document_key(*path));
        semantic_results_.erase(document_key(*path));
        server.store.close(*path);
        note_edit(server);
    }
    return {};
}

auto lsp_server::handle_hover(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }
    const lsp::hover_context context{
        .manager   = &snap.manager(),
        .ctx       = &snap.ctx(),
        .relations = [&snap] -> const lsp::relation_index& { return snap.relations(); },
        .markdown  = markdown_hover_,
    };
    return lsp::hover_at(context, *at->module, at->target).value_or(lsp::json{});
}

auto lsp_server::handle_navigation(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }

    // A declaration is its definition here
    const auto method{message.value("method", "")};
    const bool typed{method == "textDocument/typeDefinition"};
    const auto found{typed ? lsp::type_definition_at(snap.manager(), *at->module, at->target)
                           : lsp::definition_target_at(snap.manager(), *at->module, at->target)};
    if (!found) { return lsp::json{}; }

    const bool      links{typed                                  ? type_definition_links_
                          : method == "textDocument/declaration" ? declaration_links_
                                                                 : definition_links_};
    location_writer writer{snap};
    if (!links) { return writer(found->name); }
    return lsp::json::array({writer.link(*found, at->module->source)});
}

auto lsp_server::handle_inlay_hint(lsp::json_view message, lsp::analysis_snapshot& snap) const
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    if (!module) { return lsp::json::array(); }
    const auto range{params.member("range")};
    const auto start{TRY(lsp::source_position(module->source, range.member("start")))};
    const auto end{TRY(lsp::source_position(module->source, range.member("end")))};
    return lsp::inlay_hints(
        *module, snap.ctx().user_type_names, {start, end}, settings_.inlay_hints);
}

auto lsp_server::handle_code_lens(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    auto       lenses = lsp::json::array();
    if (!module) { return lenses; }

    location_writer location_of{snap};
    const auto      uri{params.member("textDocument").value("uri", std::string{})};
    const auto      lens{[&](const sema::index::symbol&       declared,
                             const std::vector<located_span>& found,
                             std::string_view                 noun) {
        const source_span name{module->ast.location_of(declared.name),
                               module->ast.end_location_of(declared.name)};
        auto              locations = lsp::json::array();
        for (const auto& at : found) { locations.push_back(location_of(at)); }
        lenses.push_back(
            {{"range", lsp::range_of(name, module->source)},
             {"command",
              {{"title", fmt::format("{} {}{}", found.size(), noun, found.size() == 1 ? "" : "s")},
               {"command", SHOW_REFERENCES},
               {"arguments",
                lsp::json::array(
                    {uri, lsp::client_position(module->source, name.start), locations})}}}});
    }};

    // Each `pub` declaration counts its uses, and an interface what implements it
    for (const auto& declared : module->index.symbols().all()) {
        const auto decl{declared.decl ? module->ast.get_as_opt<ast::decl_stmt>(*declared.decl)
                                      : stdx::none};
        if (!decl || decl->access() == ast::access_level::FILE) { continue; }
        const sema::index::symbol_ref symbol{.owner = module.get(), .name = declared.name};
        lens(declared,
             lsp::related_references(
                 snap.manager(), snap.references(), snap.relations(), symbol, false),
             "reference");
        if (decl->value && module->ast.get_as_opt<ast::interface_expr>(*decl->value)) {
            lens(declared, snap.relations().implementations_of(symbol), "implementation");
        }
    }
    return lenses;
}

auto lsp_server::handle_semantic_tokens(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    const auto method{message.value("method", "")};
    if (method == "textDocument/semanticTokens/range") {
        if (!module) { return lsp::json{{"data", lsp::json::array()}}; }
        const auto range{params.member("range")};
        const auto start{TRY(lsp::source_position(module->source, range.member("start")))};
        const auto end{TRY(lsp::source_position(module->source, range.member("end")))};
        return lsp::json{{"data",
                          lsp::token_data(lsp::semantic_tokens(
                              snap.manager(), *module, source_span{start, end}))}};
    }
    if (!module) { return lsp::json{{"data", lsp::json::array()}}; }

    // A delta from the result the client holds, or the whole of it when the server has lost that
    auto       data{lsp::semantic_tokens(snap.manager(), *module, stdx::none)};
    const auto key{document_key(*path)};
    const auto id{std::to_string(++next_semantic_result_)};
    const auto previous{params.member("previousResultId").get_as_opt<std::string>()};
    const auto held{semantic_results_.find(key)};
    lsp::json  result;
    if (method == "textDocument/semanticTokens/full/delta" && previous &&
        held != semantic_results_.end() && held->second.id == *previous) {
        result = lsp::json{{"resultId", id},
                           {"edits", lsp::semantic_token_edits(held->second.data, data)}};
    } else {
        result = lsp::json{{"resultId", id}, {"data", lsp::token_data(data)}};
    }
    semantic_results_.insert_or_assign(key, semantic_result{.id = id, .data = std::move(data)});
    return result;
}

auto lsp_server::handle_document_link(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto path{TRY(document_path(message.member("params")))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    auto       links = lsp::json::array();
    if (!module) { return links; }
    for (const auto& found : lsp::import_links(snap.manager(), *module)) {
        links.push_back({
            {"range", lsp::range_of(found.at, module->source)},
            {"target", path_utils::path_to_uri(found.target)},
        });
    }
    return links;
}

auto lsp_server::handle_document_symbol(lsp::json_view message, lsp::analysis_snapshot& snap) const
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto path{TRY(document_path(message.member("params")))};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    if (!module) { return lsp::json{}; }
    if (!hierarchical_symbols_) {
        return lsp::flat_document_symbols(
            *module, message.member("params").member("textDocument").value("uri", std::string{}));
    }
    return lsp::document_symbols(*module);
}

auto lsp_server::handle_workspace_symbol(lsp::json_view                          message,
                                         const stdx::rc<lsp::analysis_snapshot>& snap,
                                         state& server) -> lsp::reply {
    PROFILE_FUNCTION();
    auto query{message.member("params").member("query").get_as_opt<std::string>()};
    if (!query) { return lsp::reply{lsp::invalid_params("a workspace symbol query is a string")}; }

    return answer_later(message, server, [snap, query = std::move(*query)] {
        return lsp::request_result<lsp::json>{snap->workspace_symbols(query)};
    });
}

auto lsp_server::handle_completion(lsp::json_view message, lsp::analysis_snapshot& snap) const
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }

    // A bounded receiver has what its bounds give it, and any other what its type has
    const auto context{
        lsp::completion_context_at(std::string_view{at->module->source}, at->target)};
    lsp::json items;
    if (context.place == lsp::completion_place::MEMBER) {
        items = lsp::bound_member_completions(snap.manager(), *at->module, at->target);
        if (items.is_null()) {
            items = lsp::receiver_member_completions(snap.manager(),
                                                     snap.relations(),
                                                     snap.ctx().user_type_names,
                                                     *at->module,
                                                     context,
                                                     snap.ctx().applied_impls);
        }
    }
    if (context.place == lsp::completion_place::FIELD_NAME) {
        items = lsp::field_name_completions(snap.manager(), *at->module, context);
    }
    if (context.place == lsp::completion_place::STRUCT_FIELD) {
        items = lsp::struct_field_completions(
            snap.manager(), snap.relations(), snap.ctx().user_type_names, *at->module, context);
    }
    if (context.place == lsp::completion_place::IMPLICIT) {
        items = lsp::implicit_member_completions(
            snap.manager(), snap.relations(), snap.ctx().user_type_names, *at->module, context);
    }
    if (items.is_null() && context.place == lsp::completion_place::IMPLICIT) {
        items = lsp::match_arm_completions(*at->module, at->target, context);
    }
    if (context.place == lsp::completion_place::IMPORT_PATH) {
        items = lsp::import_path_completions(*at->module, context);
    }
    if (items.is_null() && context.import_name) {
        items = lsp::import_name_completions(snap.manager(), *at->module);
    }
    if (items.is_null()) {
        // An argument's place ranks the names of the type its parameter takes first
        const auto expected{
            context.place == lsp::completion_place::NAME
                ? lsp::expected_argument_type(snap.manager(), *at->module, at->target)
                : stdx::none};
        items = lsp::completion_items(*at->module, at->target, context, expected);
    }

    // A name may be one another module declares, found once enough of it is typed to search by
    const bool named{context.place == lsp::completion_place::TYPE ||
                     (context.place == lsp::completion_place::NAME && !context.import_name &&
                      !(context.top_level && context.statement_start))};
    if (named) {
        for (const auto item :
             lsp::importable_completions(snap.manager(), *at->module, context, snap.ctx())) {
            items.push_back(lsp::json{item});
        }
    }
    if (snippets_) {
        items = lsp::with_call_snippets(items, std::string_view{at->module->source}, at->target);
    }
    return lsp::completion_list(items, context.word, named);
}

auto lsp_server::handle_signature_help(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }
    return lsp::signature_help(snap.manager(),
                               snap.ctx().user_type_names,
                               *at->module,
                               at->target,
                               {.markdown = markdown_signature_, .label_offsets = label_offsets_});
}

auto lsp_server::handle_code_action(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    auto found = TRY(code_actions_for(message, snap));
    if (!versioned_edits_) { return found; }

    // Versioned when the client takes it, so an edit computed for an older buffer is refused
    auto actions = lsp::json::array();
    for (const auto action : found) {
        lsp::json versioned{action};
        if (action.member("edit").contains("changes")) {
            versioned.set("edit", versioned_edit(action.member("edit").member("changes")));
        }
        actions.push_back(std::move(versioned));
    }
    return actions;
}

auto lsp_server::versioned_edit(lsp::json_view changes) const -> lsp::json {
    auto document_changes = lsp::json::array();
    for (const auto [uri, edits] : changes.items()) {
        const auto path{path_utils::uri_to_path(uri)};
        const auto version{path ? versions_.find(document_key(*path)) : versions_.end()};
        document_changes.push_back({
            {"textDocument",
             {
                 {"uri", std::string{uri}},
                 {"version",
                  version == versions_.end() ? lsp::json{nullptr} : lsp::json{version->second}},
             }},
            {"edits", lsp::json{edits}},
        });
    }
    return lsp::json{{"documentChanges", std::move(document_changes)}};
}

auto lsp_server::code_actions_for(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    const auto params{message.member("params")};
    const auto uri{TRY(document_uri(params))};
    const auto diagnostics{params.member("context").member("diagnostics")};

    // A client may ask for some kinds only, where a kind takes in the ones written under it
    const auto only{params.member("context").member("only")};
    const auto wants{[&](std::string_view kind) {
        if (!only.is_array()) { return true; }
        return std::ranges::any_of(only, [&](lsp::json_view asked) {
            const auto prefix{asked.get_as_opt<std::string>().value_or("")};
            return kind == prefix || (kind.starts_with(prefix) && kind[prefix.size()] == '.');
        });
    }};
    auto       actions = lsp::json::array();
    if (wants("quickfix")) { actions = TRY(lsp::code_actions(uri, diagnostics)); }

    // What a diagnostic doesn't carry is found in the analysis of the text as it is now
    const auto path{path_utils::uri_to_path(uri)};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    if (!module) { return actions; }
    if (wants("quickfix")) {
        for (const auto action :
             lsp::import_actions(snap.manager(), *module, uri, diagnostics, snap.ctx())) {
            actions.push_back(lsp::json{action});
        }
    }

    // A refactor is about what's selected, in the text as the analysis read it
    if (wants("refactor")) {
        const auto range{params.member("range")};
        const auto start{lsp::source_position(module->source, range.member("start"))};
        const auto end{lsp::source_position(module->source, range.member("end"))};
        if (start && end) {
            for (const auto action : lsp::refactor_actions(
                     snap.manager(), snap.ctx().user_type_names, *module, uri, {*start, *end})) {
                actions.push_back(lsp::json{action});
            }
        }
    }

    // A source action is about the whole file, so it's offered when asked for by kind
    if (!only.is_array()) { return actions; }
    const auto all = reports_.items_of(document_key(*path));
    const auto add{[&](lsp::json action) {
        if (!action.is_null()) { actions.push_back(std::move(action)); }
    }};
    if (wants(lsp::ORGANIZE_IMPORTS_KIND)) { add(lsp::organize_imports_action(*module, uri, all)); }
    if (wants(lsp::FIX_ALL_KIND)) { add(lsp::fix_all_action(uri, all)); }
    return actions;
}

auto lsp_server::handle_references(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }

    const bool declarations{
        message.member("params").member("context").value("includeDeclaration", false)};
    location_writer location_of{snap};
    auto            locations = lsp::json::array();
    const auto definition{lsp::definition_location_at(snap.manager(), *at->module, at->target)};
    if (!definition) {
        const lsp::region_table table{std::string_view{at->module->source}};
        const auto              region{table.declared_at(at->target)};
        const auto              written{table.written_at(at->target)};
        if (written.empty()) { return lsp::json{}; }
        for (const auto& span : written) {
            if (!declarations && region && span == region->at) { continue; }
            locations.push_back(location_of({at->module->path, span}));
        }
        return locations;
    }

    // A name with no symbol, like `.len`, is only itself
    const auto symbol{lsp::symbol_at(snap.manager(), *at->module, at->target)};
    if (!symbol) {
        if (declarations) { locations.push_back(location_of(*definition)); }
        return locations;
    }
    for (const auto& ref : lsp::related_references(
             snap.manager(), snap.references(), snap.relations(), *symbol, declarations)) {
        locations.push_back(location_of(ref));
    }
    return locations;
}

auto lsp_server::handle_document_highlight(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }
    return lsp::document_highlights(snap.manager(), *at->module, at->target);
}

auto lsp_server::handle_implementation(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }
    const auto symbol{lsp::symbol_at(snap.manager(), *at->module, at->target)};
    if (!symbol) { return lsp::json{}; }

    // An interface or its member goes to what implements it, and an impl's member back to it
    location_writer location_of{snap};
    auto            locations = lsp::json::array();
    for (const auto& found : snap.relations().implementations_of(*symbol)) {
        locations.push_back(location_of(found));
    }
    if (!locations.empty()) { return locations; }
    if (const auto required{lsp::interface_member_of(snap.manager(), *symbol)}) {
        locations.push_back(location_of(lsp::location_of(*required)));
    }
    return locations;
}

auto lsp_server::renamed_region(const mod::module_t& module, source_location target) const
    -> lsp::request_result<stdx::option<lsp::region_rename>> {
    auto found{lsp::region_rename_at(module, target)};
    if (!found) { return lsp::request_failed(std::move(found.error())); }
    if (*found && !is_editable(module.path)) {
        return lsp::request_failed("The region is declared in a file outside the workspace");
    }
    return std::move(*found);
}

auto lsp_server::handle_prepare_rename(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }
    if (const auto region{TRY(renamed_region(*at->module, at->target))}) {
        return lsp::json{
            {"range", lsp::range_of(region->origin, at->module->source)},
            {"placeholder", region->name},
        };
    }

    const auto target{
        lsp::rename_target_at(snap.manager(),
                              snap.references(),
                              snap.relations(),
                              *at->module,
                              at->target,
                              [this](const auto& path) { return is_editable(path); })};
    if (!target) { return lsp::request_failed(target.error()); }
    return lsp::json{
        {"range", lsp::range_of(target->origin, at->module->source)},
        {"placeholder", target->name},
    };
}

auto lsp_server::handle_rename(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    const auto at{TRY(query_target(message, snap))};
    if (!at) { return lsp::json{}; }

    const auto new_name{message.member("params").member("newName").get_as_opt<std::string>()};
    if (!new_name) { return lsp::invalid_params("a rename's newName is a string"); }
    if (const auto region{TRY(renamed_region(*at->module, at->target))}) {
        auto edits{lsp::region_rename_edits(*at->module, *region, *new_name)};
        if (!edits) { return lsp::request_failed(std::move(edits.error())); }
        std::vector<text_replacement> replacements;
        for (auto& edit : *edits) {
            replacements.emplace_back<text_replacement>(
                {.at = edit.at, .text = std::move(edit.text)});
        }
        return workspace_edit(snap, replacements, stdx::none);
    }
    if (auto invalid{lsp::invalid_new_name(*new_name)}) {
        return lsp::request_failed(std::move(*invalid));
    }

    const auto target{
        lsp::rename_target_at(snap.manager(),
                              snap.references(),
                              snap.relations(),
                              *at->module,
                              at->target,
                              [this](const auto& path) { return is_editable(path); })};
    if (!target) { return lsp::request_failed(target.error()); }
    if (auto conflict{lsp::rename_conflict(snap.manager(), snap.relations(), *target, *new_name)}) {
        return lsp::request_failed(std::move(*conflict));
    }

    // Strings analysis couldn't tie to the field are left alone, which the client confirms
    stdx::option<lsp::json> annotation;
    if (target->unresolved_field_strings > 0) {
        annotation = lsp::json{
            {"label", "Rename"},
            {"needsConfirmation", true},
            {"description",
             fmt::format("{} `@field` string(s) spelling '{}' couldn't be tied to the field and "
                         "are left unchanged",
                         target->unresolved_field_strings,
                         target->name)},
        };
    }
    std::vector<text_replacement> edits;
    for (auto& edit : lsp::rename_edits(*target, *new_name)) {
        edits.emplace_back<text_replacement>({.at = edit.at, .text = std::move(edit.text)});
    }
    return workspace_edit(snap, edits, std::move(annotation));
}

auto lsp_server::handle_hierarchy(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    location_writer locations{snap};
    const auto      item_of{[&](const lsp::hierarchy_entry& entry) {
        lsp::json item = {
            {"name", entry.name},
            {"kind", std::to_underlying(entry.kind)},
            {"detail", entry.detail},
            {"uri", locations(entry.whole).value("uri", "")},
            {"range", locations.range_of(entry.whole)},
            {"selectionRange", locations.range_of(entry.named)},
        };
        lsp::attach_symbol(item, entry.symbol);
        return item;
    }};
    const auto calls_of{[&](const std::vector<lsp::hierarchy_call>& calls, std::string_view key) {
        auto out = lsp::json::array();
        for (const auto& call : calls) {
            auto ranges = lsp::json::array();
            for (const auto& at : call.at) { ranges.push_back(locations.range_of(at)); }
            out.push_back({{key, item_of(call.entry)}, {"fromRanges", std::move(ranges)}});
        }
        return out;
    }};
    const auto items_of{[&](const std::vector<lsp::hierarchy_entry>& entries) {
        auto out = lsp::json::array();
        for (const auto& entry : entries) { out.push_back(item_of(entry)); }
        return out;
    }};

    // Preparing reads the symbol under the cursor, and the rest the item it prepared
    const auto method{message.value("method", "")};
    const bool calls{method == "textDocument/prepareCallHierarchy"};
    if (calls || method == "textDocument/prepareTypeHierarchy") {
        const auto at{TRY(query_target(message, snap))};
        const auto symbol{at ? lsp::symbol_at(snap.manager(), *at->module, at->target)
                             : stdx::none};
        const auto entry{!symbol ? stdx::none
                         : calls ? lsp::call_entry(*symbol)
                                 : lsp::type_entry(*symbol)};
        if (!entry) { return lsp::json{}; }
        return lsp::json::array({item_of(*entry)});
    }

    const auto symbol{lsp::symbol_of_data(snap.manager(),
                                          message.member("params").member("item").member("data"))};
    if (!symbol) { return lsp::invalid_params("a hierarchy item's data names no symbol it knows"); }
    if (method == "callHierarchy/incomingCalls") {
        return calls_of(lsp::incoming_calls(snap.manager(), snap.references(), *symbol), "from");
    }
    if (method == "callHierarchy/outgoingCalls") {
        return calls_of(lsp::outgoing_calls(snap.manager(), *symbol), "to");
    }
    if (method == "typeHierarchy/supertypes") {
        return items_of(lsp::supertypes(snap.manager(), snap.relations(), *symbol));
    }
    return items_of(lsp::subtypes(snap.manager(), snap.relations(), *symbol));
}

auto lsp_server::handle_will_rename_files(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> lsp::request_result<lsp::json> {
    PROFILE_FUNCTION();
    std::vector<lsp::moved_path> moves;
    for (const auto file : message.member("params").member("files")) {
        const auto from{file.member("oldUri").get_as_opt<std::string>()};
        const auto to{file.member("newUri").get_as_opt<std::string>()};
        if (!from || !to) {
            return lsp::invalid_params("each renamed file has an oldUri and a newUri");
        }
        const auto from_path{path_utils::uri_to_path(*from)};
        const auto to_path{path_utils::uri_to_path(*to)};
        if (!from_path || !to_path) { continue; }

        // Canonical, as the module paths the moves are matched against are
        std::error_code ec;
        auto            from_canonical{std::filesystem::weakly_canonical(*from_path, ec)};
        auto            to_canonical{std::filesystem::weakly_canonical(*to_path, ec)};
        moves.emplace_back<lsp::moved_path>(
            {.from = std::move(from_canonical), .to = std::move(to_canonical)});
    }

    std::vector<text_replacement> edits;
    for (auto& found : lsp::import_edits(snap.manager(), moves)) {
        if (is_editable(found.at.path)) {
            edits.emplace_back<text_replacement>({.at = found.at, .text = std::move(found.text)});
        }
    }
    if (edits.empty()) { return lsp::json{}; }
    return workspace_edit(snap, edits, stdx::none);
}

auto lsp_server::workspace_edit(lsp::analysis_snapshot&           snap,
                                gsl::span<const text_replacement> replacements,
                                stdx::option<lsp::json>           annotation) -> lsp::json {
    constexpr std::string_view ANNOTATION{"confirm"};
    const bool                 annotated{annotation && versioned_edits_ && change_annotations_};

    // Grouped by file, in the order each file is first reached
    std::vector<std::pair<std::filesystem::path, lsp::json>> edits_by_file;
    location_writer                                          locations{snap};
    for (const auto& replacement : replacements) {
        auto file{std::ranges::find(
            edits_by_file, replacement.at.path, &decltype(edits_by_file)::value_type::first)};
        if (file == edits_by_file.end()) {
            file =
                edits_by_file.emplace(edits_by_file.end(), replacement.at.path, lsp::json::array());
        }
        lsp::json edit = {
            {"range", locations.range_of(replacement.at)},
            {"newText", replacement.text},
        };
        if (annotated) { edit.set("annotationId", ANNOTATION); }
        file->second.push_back(std::move(edit));
    }

    // Versioned when the client takes it, so an edit computed for an older buffer is refused
    if (versioned_edits_) {
        auto document_changes = lsp::json::array();
        for (auto& [path, edits] : edits_by_file) {
            const auto version{versions_.find(document_key(path))};
            document_changes.push_back({
                {"textDocument",
                 {
                     {"uri", path_utils::path_to_uri(path)},
                     {"version",
                      version == versions_.end() ? lsp::json{nullptr} : lsp::json{version->second}},
                 }},
                {"edits", std::move(edits)},
            });
        }
        lsp::json edit{{"documentChanges", std::move(document_changes)}};
        if (annotated) { edit.set("changeAnnotations", {{ANNOTATION, std::move(*annotation)}}); }
        return edit;
    }

    auto changes = lsp::json::object();
    for (auto& [path, edits] : edits_by_file) {
        changes.set(path_utils::path_to_uri(path), std::move(edits));
    }
    return lsp::json{{"changes", std::move(changes)}};
}

auto lsp_server::is_editable(const std::filesystem::path& path) const -> bool {
    if (versions_.contains(document_key(path))) { return true; }
    return std::ranges::any_of(workspace_roots_,
                               [&](const auto& root) { return path_utils::is_within(path, root); });
}

auto lsp_server::handle_formatting(lsp::json_view message, state& server) -> lsp::reply {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{document_path(params)};
    if (!path) { return lsp::reply{stdx::err{path.error()}}; }
    auto text{*path ? server.store.text_of(**path) : stdx::none};
    if (!text) { return lsp::reply{lsp::json{}}; }

    // A tab size outside these bounds is a client mistake, and zero would flatten every indent
    constexpr i64           MIN_TAB_SIZE{1};
    constexpr i64           MAX_TAB_SIZE{16};
    lsp::formatting_options opts{.max_width = settings_.max_width};
    if (const auto tab_size{params.member("options").member("tabSize").get_as_opt<i64>()}) {
        opts.indent_spaces = static_cast<u16>(std::clamp(*tab_size, MIN_TAB_SIZE, MAX_TAB_SIZE));
    }

    // A range or a typed `}` formats the declarations on its lines
    const auto          method{message.value("method", "")};
    stdx::option<usize> first_line;
    usize               last_line{0};
    if (method == "textDocument/rangeFormatting") {
        const auto range{params.member("range")};
        const auto start{range.member("start").member("line").get_as_opt<usize>()};
        const auto end{range.member("end").member("line").get_as_opt<usize>()};
        if (!start || !end || *end < *start) {
            return lsp::reply{lsp::invalid_params("a formatting range is a range")};
        }
        // A selection of whole lines ends at the start of the line after them
        const bool line_end{range.member("end").member("character").get_as_opt<usize>() == 0};
        first_line = start;
        last_line  = line_end && *end > *start ? *end - 1 : *end;
    } else if (method == "textDocument/onTypeFormatting") {
        const auto line{params.member("position").member("line").get_as_opt<usize>()};
        if (!line) { return lsp::reply{lsp::invalid_params("a typed character has a position")}; }
        first_line = line;
        last_line  = *line;
    }

    // Formatting a large file takes long enough to hold up every request behind it
    return answer_later(message, server, [text = std::move(*text), opts, first_line, last_line] {
        return lsp::request_result<lsp::json>{
            first_line ? lsp::format_range(text, *first_line, last_line, opts)
                       : lsp::format(text, opts)};
    });
}

// Read from the text as it is now, parsed on its own, so they never wait on an analysis
auto lsp_server::handle_syntax_ranges(lsp::json_view message, state& server) -> lsp::reply {
    PROFILE_FUNCTION();
    const auto params{message.member("params")};
    const auto path{document_path(params)};
    if (!path) { return lsp::reply{stdx::err{path.error()}}; }
    auto text{*path ? server.store.text_of(**path) : stdx::none};
    if (!text) { return lsp::reply{lsp::json{}}; }
    if (message.value("method", "") == "textDocument/foldingRange") {
        return answer_later(message, server, [text = std::move(*text)] {
            return lsp::request_result<lsp::json>{lsp::folding_ranges(text)};
        });
    }

    const auto positions{params.member("positions")};
    if (!positions.is_array()) {
        return lsp::reply{lsp::invalid_params("selection range positions are an array")};
    }
    std::vector<source_location> at;
    for (usize i{0}; i < positions.size(); ++i) {
        auto target{lsp::source_position(*text, positions[i])};
        if (!target) { return lsp::reply{stdx::err{target.error()}}; }
        at.push_back(*target);
    }
    return answer_later(message, server, [text = std::move(*text), at = std::move(at)] {
        return lsp::request_result<lsp::json>{lsp::selection_ranges(text, at)};
    });
}

auto lsp_server::publish_pending_diagnostics(lsp::document_store& store, u64 revision) -> void {
    PROFILE_FUNCTION();
    // The versions the editor's documents had when the analysis read them
    const auto analyzed{versions_analyzed_.find(revision)};
    const auto versions{analyzed == versions_analyzed_.end() ? document_versions{}
                                                             : analyzed->second};
    // A revision is installed again when the rest of its workspace is analyzed, so its own stay
    std::erase_if(versions_analyzed_,
                  [revision](const auto& entry) { return entry.first < revision; });

    bool       changed{false};
    const auto snapshot{store.shared_snapshot()};
    for (auto& [touched_path, diagnostics] : store.take_pending_diagnostics()) {
        const auto key{document_key(touched_path)};
        const auto version{versions.find(key)};
        // An open document also fades the `@cfg` arms this configuration leaves out
        const auto shown{version != versions.end() && snapshot ? snapshot->module_of(touched_path)
                                                               : stdx::none};
        if (shown) {
            for (const auto hint : lsp::inactive_cfg_hints(*shown, snapshot->ctx())) {
                diagnostics.push_back(lsp::json{hint});
            }
        }
        changed |= reports_.record(key,
                                   touched_path,
                                   lsp::json{diagnostics.view()},
                                   version == versions.end() ? stdx::none
                                                             : stdx::option<i64>{version->second});
        // A client that pulls its diagnostics would show pushed ones a second time
        if (pulls_diagnostics_) { continue; }
        auto params = lsp::json{{"diagnostics", std::move(diagnostics)}};
        if (version != versions.end()) { params.set("version", version->second); }

        // Republishes only if reported state changed; version bumps count to sync diagnostics
        const auto published{published_.find(key)};
        const auto unchanged{published == published_.end()
                                 ? params["diagnostics"].empty() && version == versions.end()
                                 : published->second == params};
        if (unchanged) { continue; }
        auto message = params;
        message.set("uri", path_utils::path_to_uri(touched_path));
        lsp::write_message(
            std::cout, make_notification("textDocument/publishDiagnostics", std::move(message)));
        if (params["diagnostics"].empty() && version == versions.end()) {
            published_.erase(key);
        } else {
            published_.insert_or_assign(key, std::move(params));
        }
    }
    if (!changed) { return; }

    // A pull held for a change has one to report, and a client that only asks when told is told
    for (const auto& held : std::exchange(held_workspace_pulls_, {})) {
        respond(held, reports_.workspace_report(held.member("params").member("previousResultIds")));
    }
    if (pulls_diagnostics_ && refreshes_diagnostics_) {
        lsp::write_message(std::cout,
                           lsp::json{
                               {"jsonrpc", "2.0"},
                               {"id", fmt::format("ghoti/request/{}", next_client_request_++)},
                               {"method", "workspace/diagnostic/refresh"},
                           });
    }
}

auto lsp_server::handle_document_diagnostic(lsp::json_view message)
    -> lsp::request_result<lsp::json> {
    const auto params{message.member("params")};
    const auto path{TRY(document_path(params))};
    if (!path) { return lsp::json{{"kind", "full"}, {"items", lsp::json::array()}}; }
    return reports_.document_report(document_key(*path),
                                    params.member("previousResultId").get_as_opt<std::string>());
}

auto lsp_server::handle_workspace_diagnostic(lsp::json_view message) -> lsp::reply {
    // With nothing new to say the request waits, which is how a client is told when there is
    const auto previous{message.member("params").member("previousResultIds")};
    if (!reports_.differs_from(previous)) {
        held_workspace_pulls_.emplace_back(message);
        return stdx::none;
    }
    return lsp::request_result<lsp::json>{reports_.workspace_report(previous)};
}

auto lsp_server::handle_watched_files(lsp::json_view message, state& server) -> void {
    PROFILE_FUNCTION();
    // LSP's `FileChangeType`
    constexpr i64                      CREATED{1};
    constexpr i64                      DELETED{3};
    std::vector<std::filesystem::path> created, deleted;
    bool                               any{false};
    bool                               manifest{false};
    for (const auto change : message.member("params").member("changes")) {
        const auto uri{change.member("uri").get_as_opt<std::string>()};
        const auto path{uri ? path_utils::uri_to_path(*uri) : stdx::none};
        if (!path || path->extension() != ".gh") { continue; }
        // A file under a folder the workspace scan skips stays out of it
        const bool excluded{std::ranges::any_of(*path, [&](const std::filesystem::path& part) {
            return std::ranges::contains(settings_.workspace_excludes, part.string());
        })};
        if (excluded) { continue; }
        any      = true;
        manifest = manifest || path->filename() == file_cache::MANIFEST_NAME;
        const auto type{change.value("type", i64{0})};
        if (type == CREATED) { created.emplace_back(*path); }
        if (type == DELETED) { deleted.emplace_back(*path); }
    }
    if (!any) { return; }
    // A manifest that changed is read again, since it says what the workspace's imports reach
    if (manifest) { reload_packages(server); }
    server.store.disk_changed(created, deleted);
    note_edit(server);
}

} // namespace ghoti::cmd
