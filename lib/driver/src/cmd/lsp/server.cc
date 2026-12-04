#include "driver/cmd/lsp/server.hh"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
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
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/lsp/builtin_file.hh"
#include "driver/cmd/lsp/code_actions.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/event_queue.hh"
#include "driver/cmd/lsp/formatting.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/member_completion.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/signature_help.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "driver/cmd/lsp/worker.hh"
#include "driver/cmd/lsp/workspace_scan.hh"
#include "driver/platform/win32.hh"
#include "ghoti/config.h"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"

namespace ghoti::cmd {

namespace {

auto make_response(lsp::json id, lsp::json result) -> lsp::json {
    return {
        {"jsonrpc", "2.0"},
        {"id", std::move(id)},
        {"result", std::move(result)},
    };
}

auto make_error_response(lsp::json id, i32 code, std::string_view message) -> lsp::json {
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

// The text a location in another file is measured against
auto text_at(lsp::analysis_snapshot& snap, const std::filesystem::path& path) -> std::string {
    return snap.text_of(path).value_or(std::string{});
}

// UTF-8 when the client offers it, since compiler locations already count bytes
auto negotiate_position_encoding(lsp::json_view params) -> lsp::position_encoding {
    for (const auto encoding :
         params.member("capabilities").member("general").member("positionEncodings")) {
        if (encoding.is_string() && encoding.get<std::string>() == "utf-8") {
            return lsp::position_encoding::UTF8;
        }
    }
    return lsp::position_encoding::UTF16;
}

auto write_null_id(lsp::json_view message) -> void {
    lsp::write_message(std::cout, make_response(message.at("id"), nullptr));
}

// The id of a request, absent for a notification
auto request_id(lsp::json_view message) -> stdx::option<lsp::json> {
    if (!message.is_object() || !message.contains("id") || !message.contains("method")) {
        return stdx::none;
    }
    return lsp::json{message.at("id")};
}

// Requests answered from an analysis, which must cover the text as it was when they arrived
auto is_analysis_query(std::string_view method) -> bool {
    return method == "textDocument/hover" || method == "textDocument/definition" ||
           method == "textDocument/documentSymbol" || method == "workspace/symbol" ||
           method == "textDocument/completion" || method == "textDocument/references" ||
           method == "textDocument/rename" || method == "textDocument/prepareRename" ||
           method == "textDocument/signatureHelp";
}

auto write_cancelled(lsp::json_view id) -> void {
    lsp::write_message(std::cout, make_error_response(id, REQUEST_CANCELLED, "request cancelled"));
}

auto is_exit(lsp::json_view message) -> bool {
    return message.is_object() && message.member("method") == "exit";
}

// The ids every `$/cancelRequest` in `batch` names
auto cancelled_request_ids(const std::vector<lsp::server_event>& batch) -> std::vector<lsp::json> {
    std::vector<lsp::json> ids;
    for (const auto& event : batch) {
        const auto message{event.as_opt<lsp::inbound_message>()};
        if (!message || !*message || !(*message)->is_object() ||
            (*message)->member("method") != "$/cancelRequest") {
            continue;
        }
        if (const auto id{(*message)->member("params").find("id")}) { ids.emplace_back(*id); }
    }
    return ids;
}

// The document a request names, throwing `invalid_params` when it names none
auto document_uri(lsp::json_view params) -> std::string {
    const auto uri{params.member("textDocument").member("uri")};
    if (!uri.is_string()) { throw lsp::invalid_params{"textDocument.uri is a string"}; }
    return uri.get<std::string>();
}

auto document_path(lsp::json_view params) -> stdx::option<std::filesystem::path> {
    return path_utils::uri_to_path(document_uri(params));
}

// How an open document's version is found again from a module's path, which is canonical
auto document_key(const std::filesystem::path& path) -> std::string {
    std::error_code ec;
    const auto      canonical{std::filesystem::weakly_canonical(path, ec)};
    return path_utils::display(ec ? path : canonical);
}

// The module and position a `TextDocumentPositionParams` request asks about
struct query_at {
    gsl::not_null<mod::module_t*> module;
    source_location               target;
};

auto query_target(lsp::json_view message, lsp::analysis_snapshot& snap) -> stdx::option<query_at> {
    const auto params{message.at("params")};
    const auto path{document_path(params)};
    const auto module{path ? snap.module_of(*path) : stdx::none};
    if (!module) { return stdx::none; }
    return query_at{.module = module.get(),
                    .target = lsp::source_position(module->source, params.member("position"))};
}

auto location_of(const located_span& loc, lsp::analysis_snapshot& snap) -> lsp::json {
    // The `builtin` module has no file of its own, so it's shown in a copy of its source
    const auto& manager{snap.manager()};
    if (manager.has_builtin_module() && manager.builtin_module().path == loc.path) {
        const auto& source{manager.builtin_module().source};
        if (const auto file{lsp::builtin_module_file(std::string_view{source})}) {
            return {
                {"uri", path_utils::path_to_uri(*file)},
                {"range", lsp::range_of(loc.span, std::string_view{source})},
            };
        }
    }
    return {
        {"uri", path_utils::path_to_uri(loc.path)},
        {"range", lsp::range_of(loc.span, text_at(snap, loc.path))},
    };
}

} // namespace

// Everything one run of the server owns, torn down in reverse: the worker stops before the store
// and the queue it reports into go away
struct lsp_server::state {
    lsp::event_queue<lsp::server_event> events;
    lsp::document_store                 store;
    lsp::analysis_worker                worker;

    explicit state(std::ostream& error_stream)
        : store{error_stream}, worker{error_stream, [this](stdx::box<lsp::analysis_snapshot> done) {
                                          events.push(std::move(done));
                                      }} {}
};

auto lsp_server::execute() -> stdx::result<void, clap::error> {
#if GHOTI_WINDOWS
    win32::set_binary_stdio();
#endif
    // `std::cin` flushes `std::cout` before each read. The reader thread would then write the
    // loop's output too, and wait on a client that isn't reading until it can write its own message
    std::cin.tie(nullptr);

    state server{error_stream_};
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
        auto first{rebuild_due_ ? server.events.pop_until(*rebuild_due_)
                                : stdx::option<lsp::server_event>{server.events.pop()}};
        if (!first) {
            start_analysis(server);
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
        if (auto snapshot{event.as_opt<stdx::box<lsp::analysis_snapshot>>()}) {
            handle_finished_analysis(std::move(*snapshot), server);
            continue;
        }

        auto& message{event.as<lsp::inbound_message>()};
        if (!message) {
            // A body that isn't JSON leaves the stream framed, so the client can keep going
            if (message.error() != lsp::read_failure::INVALID_JSON) { return false; }
            lsp::write_message(std::cout, make_error_response(nullptr, PARSE_ERROR, "parse error"));
            continue;
        }

        if (const auto id{request_id(*message)};
            id && std::ranges::find(cancelled_ids, *id) != cancelled_ids.end()) {
            write_cancelled(*id);
            continue;
        }

        bool keep_going{true};
        guarded(*message, [&] { keep_going = handle_message(*message, server); });
        if (!keep_going) { return false; }
    }
    return true;
}

auto lsp_server::guarded(lsp::json_view message, const std::function<void()>& handler) -> void {
    const auto answer_invalid_params{[&](std::string_view what) {
        if (const auto id{request_id(message)}) {
            lsp::write_message(std::cout, make_error_response(*id, INVALID_PARAMS, what));
        }
    }};
    try {
        handler();
    } catch (const lsp::invalid_params& ex) {
        answer_invalid_params(ex.what());
    } catch (const lsp::json_error& ex) {
        answer_invalid_params(ex.what());
    } catch (const std::exception& ex) {
        fmt::println(error_stream_, "lsp: error handling message: {}", ex.what());
        if (const auto id{request_id(message)}) {
            lsp::write_message(std::cout,
                               make_error_response(*id, INTERNAL_ERROR, "internal error"));
        }
    }
}

auto lsp_server::handle_message(lsp::json_view message, state& server) -> bool {
    // Anything but a request/notification object is an invalid request
    if (!message.member("method").is_string()) {
        lsp::write_message(
            std::cout,
            make_error_response(message.member("id"), INVALID_REQUEST, "invalid request"));
        return true;
    }
    const auto method{message.at("method").get<std::string>()};
    const auto is_request{message.contains("id")};
    if (method == "exit") { return false; }

    // After `shutdown` only `exit` is expected
    if (shutdown_received_) {
        if (is_request) {
            lsp::write_message(std::cout,
                               make_error_response(message.at("id"),
                                                   INVALID_REQUEST,
                                                   "the server is shutting down"));
        }
        return true;
    }
    if (!initialize_received_ && method != "initialize") {
        if (is_request) {
            lsp::write_message(std::cout,
                               make_error_response(message.at("id"),
                                                   SERVER_NOT_INITIALIZED,
                                                   "the server is not initialized"));
        }
        return true;
    }

    if (method == "initialize") {
        handle_initialize(message);
    } else if (method == "shutdown") {
        handle_shutdown(message);
    } else if (method == "initialized") {
        handle_initialized(message, server);
    } else if (method == "textDocument/didOpen") {
        handle_did_open(message, server);
    } else if (method == "textDocument/didChange") {
        handle_did_change(message, server);
    } else if (method == "textDocument/didClose") {
        handle_did_close(message, server);
    } else if (method == "$/cancelRequest") {
        handle_cancel_request(message);
    } else if (method == "textDocument/codeAction") {
        handle_code_action(message, server);
    } else if (method == "textDocument/formatting") {
        handle_formatting(message, server.store);
    } else if (is_analysis_query(method)) {
        // Answered against the analysis of the text as it is now, once there is one
        if (auto snapshot{server.store.snapshot()}; snapshot && server.store.is_current()) {
            answer_query(message, *snapshot);
        } else {
            parked_queries_.emplace_back(message, server.store.revision());
            start_analysis(server);
        }
    } else if (is_request) {
        lsp::write_message(
            std::cout, make_error_response(message.at("id"), METHOD_NOT_FOUND, "method not found"));
    }
    return true;
}

auto lsp_server::answer_query(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    const auto method{message.at("method").get<std::string>()};
    if (method == "textDocument/hover") {
        handle_hover(message, snap);
    } else if (method == "textDocument/definition") {
        handle_definition(message, snap);
    } else if (method == "textDocument/signatureHelp") {
        handle_signature_help(message, snap);
    } else if (method == "textDocument/documentSymbol") {
        handle_document_symbol(message, snap);
    } else if (method == "workspace/symbol") {
        handle_workspace_symbol(message, snap);
    } else if (method == "textDocument/completion") {
        handle_completion(message, snap);
    } else if (method == "textDocument/references") {
        handle_references(message, snap);
    } else if (method == "textDocument/prepareRename") {
        handle_prepare_rename(message, snap);
    } else if (method == "textDocument/rename") {
        handle_rename(message, snap);
    }
}

auto lsp_server::handle_finished_analysis(stdx::box<lsp::analysis_snapshot> snapshot, state& server)
    -> void {
    PROFILE_FUNCTION();
    server.store.install(std::move(snapshot));
    publish_pending_diagnostics(server.store);

    // Diagnostics go first, so a query waiting on this analysis sees the client already has them
    auto installed{server.store.snapshot()};
    if (!installed) { return; }
    std::erase_if(parked_queries_, [&](const parked_query& query) {
        if (query.revision > installed->revision()) { return false; }
        guarded(query.message, [&] { answer_query(query.message, *installed); });
        return true;
    });
    if (!parked_queries_.empty()) { start_analysis(server); }
}

auto lsp_server::handle_cancel_request(lsp::json_view message) -> void {
    const auto id{message.member("params").find("id")};
    if (!id) { return; }

    // A request already answered has nothing left to cancel
    std::erase_if(parked_queries_, [&](const parked_query& query) {
        if (query.message.member("id") != *id) { return false; }
        write_cancelled(*id);
        return true;
    });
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
    if (server.store.is_current() || (analyzing_revision_ && *analyzing_revision_ == revision)) {
        return;
    }
    server.worker.schedule(server.store.inputs());
    analyzing_revision_ = revision;
}

auto lsp_server::handle_initialize(lsp::json_view message) -> void {
    const auto params{message.member("params")};
    initialize_received_ = true;
    versioned_edits_     = params.member("capabilities")
                               .member("workspace")
                               .member("workspaceEdit")
                               .value("documentChanges", false);

    workspace_roots_.clear();
    if (const auto folders{params.member("workspaceFolders")};
        folders.is_array() && !folders.empty()) {
        for (const auto folder : folders) {
            const auto uri{folder.member("uri")};
            if (!uri.is_string()) { continue; }
            if (const auto path{path_utils::uri_to_path(uri.get<std::string>())}) {
                workspace_roots_.emplace_back(*path);
            }
        }
    } else if (const auto root_uri{params.member("rootUri")}; root_uri.is_string()) {
        if (const auto path{path_utils::uri_to_path(root_uri.get<std::string>())}) {
            workspace_roots_.emplace_back(*path);
        }
    }

    // Canonical, as the module paths a rename checks against them are
    for (auto& root : workspace_roots_) {
        std::error_code ec;
        if (auto canonical{std::filesystem::weakly_canonical(root, ec)}; !ec) {
            root = std::move(canonical);
        }
    }

    const auto encoding{negotiate_position_encoding(params)};
    lsp::set_position_encoding(encoding);
    const lsp::json capabilities{
        {"positionEncoding", lsp::position_encoding_name(encoding)},
        {"textDocumentSync", std::to_underlying(lsp::document_sync_kind::INCREMENTAL)},
        {"hoverProvider", true},
        {"signatureHelpProvider", {{"triggerCharacters", lsp::json::array({"(", ","})}}},
        {"definitionProvider", true},
        {"documentSymbolProvider", true},
        {"workspaceSymbolProvider", true},
        {"completionProvider", {{"triggerCharacters", lsp::json::array({"."})}}},
        {"codeActionProvider", true},
        {"referencesProvider", true},
        {"renameProvider", {{"prepareProvider", true}}},
        {"documentFormattingProvider", true},
    };
    const lsp::json server_info{{"name", "ghoti"}, {"version", GHOTI_VERSION_STR}};
    lsp::write_message(std::cout,
                       make_response(message.at("id"),
                                     {
                                         {"capabilities", capabilities},
                                         {"serverInfo", server_info},
                                     }));
}

auto lsp_server::handle_initialized(lsp::json_view, state& server) -> void {
    PROFILE_FUNCTION();
    if (workspace_roots_.empty()) { return; }

    server.store.add_known_roots(
        lsp::discover_workspace_files(workspace_roots_, workspace_excludes_, workspace_file_cap_));
    note_edit(server);
}

auto lsp_server::handle_shutdown(lsp::json_view message) -> void {
    shutdown_received_ = true;
    write_null_id(message);
}

auto lsp_server::handle_did_open(lsp::json_view message, state& server) -> void {
    PROFILE_FUNCTION();
    const auto doc{message.at("params").at("textDocument")};
    const auto path{document_path(message.at("params"))};
    if (!path) { return; }

    versions_.insert_or_assign(document_key(*path), doc.value("version", i64{0}));
    server.store.edit(*path, doc.at("text").get<std::string>());
    note_edit(server);
}

auto lsp_server::handle_did_change(lsp::json_view message, state& server) -> void {
    PROFILE_FUNCTION();
    const auto params{message.at("params")};
    const auto path{document_path(params)};
    const auto changes{params.at("contentChanges")};
    if (!path || changes.empty()) { return; }

    versions_.insert_or_assign(document_key(*path),
                               params.at("textDocument").value("version", i64{0}));
    auto text{
        lsp::apply_content_changes(server.store.text_of(*path).value_or(std::string{}), changes)};
    server.store.edit(*path, std::move(text));
    note_edit(server);
}

auto lsp_server::handle_did_close(lsp::json_view message, state& server) -> void {
    PROFILE_FUNCTION();
    if (const auto path{document_path(message.at("params"))}) {
        versions_.erase(document_key(*path));
        server.store.close(*path);
        note_edit(server);
    }
}

auto lsp_server::handle_hover(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    const auto hover{
        lsp::hover_at(snap.manager(), snap.ctx().user_type_names, *at->module, at->target)};
    if (!hover) { return write_null_id(message); }
    lsp::write_message(std::cout, make_response(message.at("id"), *hover));
}

auto lsp_server::handle_definition(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    const auto definition{lsp::definition_location_at(*at->module, at->target)};
    if (!definition) { return write_null_id(message); }
    lsp::write_message(std::cout, make_response(message.at("id"), location_of(*definition, snap)));
}

auto lsp_server::handle_document_symbol(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> void {
    PROFILE_FUNCTION();
    const auto path{document_path(message.at("params"))};
    if (!path) { return write_null_id(message); }

    const auto module{snap.module_of(*path)};
    if (!module) { return write_null_id(message); }

    lsp::write_message(std::cout, make_response(message.at("id"), lsp::document_symbols(*module)));
}

auto lsp_server::handle_workspace_symbol(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> void {
    PROFILE_FUNCTION();
    const auto query{message.at("params").member("query")};
    if (!query.is_string()) { throw lsp::invalid_params{"a workspace symbol query is a string"}; }
    auto symbols = snap.workspace_symbols(query.get<std::string>());
    lsp::write_message(std::cout, make_response(message.at("id"), std::move(symbols)));
}

auto lsp_server::handle_completion(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    auto items = lsp::bound_member_completions(snap.manager(), *at->module, at->target);
    if (items.is_null()) { items = lsp::completion_items(*at->module, at->target); }
    lsp::write_message(std::cout, make_response(message.at("id"), std::move(items)));
}

auto lsp_server::handle_signature_help(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    lsp::write_message(
        std::cout,
        make_response(message.at("id"),
                      lsp::signature_help(
                          snap.manager(), snap.ctx().user_type_names, *at->module, at->target)));
}

auto lsp_server::handle_code_action(lsp::json_view message, state& server) -> void {
    PROFILE_FUNCTION();
    const auto params{message.at("params")};
    const auto uri{document_uri(params)};
    const auto diagnostics{params.at("context").at("diagnostics")};

    // A fix that edits a capture clause finds the closure in the latest analysis
    auto actions = lsp::code_actions(uri, diagnostics);
    if (const auto path{path_utils::uri_to_path(uri)}) {
        if (auto snapshot{server.store.snapshot()}) {
            if (const auto module{snapshot->module_of(*path)}) {
                for (const auto action : lsp::capture_actions(uri, *module, diagnostics)) {
                    actions.push_back(action);
                }
            }
        }
    }
    lsp::write_message(std::cout, make_response(message.at("id"), std::move(actions)));
}

auto lsp_server::handle_references(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    const auto definition{lsp::definition_location_at(*at->module, at->target)};
    if (!definition) { return write_null_id(message); }

    // The declaration can also be in its own index entry, so a location is listed once
    std::vector<located_span> found;
    if (message.at("params").member("context").value("includeDeclaration", false)) {
        found.emplace_back(*definition);
    }
    for (const auto& ref : lsp::find_references(snap.manager(), *definition)) {
        if (std::ranges::find(found, ref) == found.end()) { found.emplace_back(ref); }
    }

    auto locations = lsp::json::array();
    for (const auto& loc : found) { locations.push_back(location_of(loc, snap)); }
    lsp::write_message(std::cout, make_response(message.at("id"), std::move(locations)));
}

auto lsp_server::handle_prepare_rename(lsp::json_view message, lsp::analysis_snapshot& snap)
    -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    const auto target{
        lsp::rename_target_at(snap.manager(), *at->module, at->target, [this](const auto& path) {
            return is_editable(path);
        })};
    if (!target) {
        return lsp::write_message(
            std::cout, make_error_response(message.at("id"), REQUEST_FAILED, target.error()));
    }
    lsp::write_message(
        std::cout,
        make_response(message.at("id"),
                      {
                          {"range", lsp::range_of(target->origin, at->module->source)},
                          {"placeholder", target->name},
                      }));
}

auto lsp_server::handle_rename(lsp::json_view message, lsp::analysis_snapshot& snap) -> void {
    PROFILE_FUNCTION();
    const auto at{query_target(message, snap)};
    if (!at) { return write_null_id(message); }

    const auto new_name_value{message.at("params").member("newName")};
    if (!new_name_value.is_string()) {
        throw lsp::invalid_params{"a rename's newName is a string"};
    }
    const auto new_name{new_name_value.get<std::string>()};
    if (const auto invalid{lsp::invalid_new_name(new_name)}) {
        return lsp::write_message(std::cout,
                                  make_error_response(message.at("id"), REQUEST_FAILED, *invalid));
    }

    const auto target{
        lsp::rename_target_at(snap.manager(), *at->module, at->target, [this](const auto& path) {
            return is_editable(path);
        })};
    if (!target) {
        return lsp::write_message(
            std::cout, make_error_response(message.at("id"), REQUEST_FAILED, target.error()));
    }

    // Grouped by file, in the order each file is first reached
    std::vector<std::pair<std::filesystem::path, lsp::json>> edits_by_file;
    const auto add_edit = [&](const located_span& loc) {
        auto file{std::ranges::find(
            edits_by_file, loc.path, &decltype(edits_by_file)::value_type::first)};
        if (file == edits_by_file.end()) {
            file = edits_by_file.emplace(edits_by_file.end(), loc.path, lsp::json::array());
        }
        file->second.push_back({
            {"range", lsp::range_of(loc.span, text_at(snap, loc.path))},
            {"newText", new_name},
        });
    };
    add_edit(target->definition);
    for (const auto& ref : target->references) {
        if (ref != target->definition) { add_edit(ref); }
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
        return lsp::write_message(
            std::cout,
            make_response(message.at("id"), {{"documentChanges", std::move(document_changes)}}));
    }

    auto changes = lsp::json::object();
    for (auto& [path, edits] : edits_by_file) {
        changes.set(path_utils::path_to_uri(path), std::move(edits));
    }
    lsp::write_message(std::cout,
                       make_response(message.at("id"), {{"changes", std::move(changes)}}));
}

auto lsp_server::is_editable(const std::filesystem::path& path) const -> bool {
    if (versions_.contains(document_key(path))) { return true; }
    return std::ranges::any_of(workspace_roots_,
                               [&](const auto& root) { return path_utils::is_within(path, root); });
}

auto lsp_server::handle_formatting(lsp::json_view message, lsp::document_store& store) -> void {
    PROFILE_FUNCTION();
    const auto params{message.at("params")};
    const auto path{document_path(params)};
    if (!path) { return write_null_id(message); }

    const auto text{store.text_of(*path)};
    if (!text) { return write_null_id(message); }

    // A tab size outside these bounds is a client mistake, and zero would flatten every indent
    constexpr i64           MIN_TAB_SIZE{1};
    constexpr i64           MAX_TAB_SIZE{16};
    lsp::formatting_options opts{};
    if (const auto tab_size{params.member("options").member("tabSize")};
        tab_size.is_number_integer()) {
        opts.indent_spaces =
            static_cast<u16>(std::clamp(tab_size.get<i64>(), MIN_TAB_SIZE, MAX_TAB_SIZE));
    }

    const auto edits = lsp::format(*text, opts);
    lsp::write_message(std::cout, make_response(message.at("id"), edits));
}

auto lsp_server::publish_diagnostics(const std::filesystem::path& path, lsp::json_view diagnostics)
    -> void {
    lsp::write_message(std::cout,
                       make_notification("textDocument/publishDiagnostics",
                                         {
                                             {"uri", path_utils::path_to_uri(path)},
                                             {"diagnostics", diagnostics},
                                         }));
}

auto lsp_server::publish_pending_diagnostics(lsp::document_store& store) -> void {
    PROFILE_FUNCTION();
    for (const auto& [touched_path, diagnostics] : store.take_pending_diagnostics()) {
        publish_diagnostics(touched_path, diagnostics);
    }
}

} // namespace ghoti::cmd
