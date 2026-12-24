#include "driver/cmd/lsp/supervisor.hh"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/server_log.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "driver/platform/win32.hh"
#include "ghoti/config.h"
#include "support/subprocess.hh"

namespace ghoti::lsp {

namespace {

// How many of the client's last messages a crash report keeps
constexpr usize RECENT_MESSAGES{64};

[[nodiscard]] auto is_response(json_view message) -> bool {
    return !message.contains("method") && message.contains("id");
}

// Past this a message's text is scanned for what a relay needs rather than parsed
constexpr usize SCANNED_BYTES{static_cast<const usize>(16 * 1'024)};

// String or number after the first `"key":` in `body` (safe as string quotes are escaped)
[[nodiscard]] auto value_after(std::string_view body, std::string_view key) -> stdx::option<json> {
    const auto needle{fmt::format("\"{}\":", key)};
    auto       at{body.find(needle)};
    if (at == std::string_view::npos) { return stdx::none; }
    at = body.find_first_not_of(" \t\r\n", at + needle.size());
    if (at == std::string_view::npos) { return stdx::none; }
    usize end{at};
    if (body[at] == '"') {
        end = body.find('"', at + 1);
        while (end != std::string_view::npos && body[end - 1] == '\\') {
            end = body.find('"', end + 1);
        }
        if (end == std::string_view::npos) { return stdx::none; }
        ++end;
    } else {
        end = body.find_first_of(",}] \t\r\n", at);
        if (end == std::string_view::npos) { return stdx::none; }
    }
    return json::parse(body.substr(at, end - at));
}

} // namespace

auto server_head(std::string_view body) -> stdx::option<json> {
    // A notification has no `id` to read, and a response or request writes it first
    if (body.starts_with(R"({"jsonrpc")")) { return json::object(); }
    if (body.starts_with(R"({"id":)")) {
        const auto id{value_after(body.substr(0, 128), "id")};
        if (!id) { return json::parse_top_level(body); }
        json       head{{"id", *id}};
        const auto rest{body.substr(0, 256)};
        if (rest.contains(R"("method":)")) {
            if (auto method{value_after(rest, "method")}) {
                head.set("method", std::move(*method));
            }
        }
        return head;
    }
    return json::parse_top_level(body);
}

auto client_head(std::string_view body) -> stdx::option<json> {
    if (body.size() <= SCANNED_BYTES) { return json::parse_client_head(body); }
    // Only a document's opening and changes are scanned, which carry no `id` and are the large ones
    const auto method{value_after(body, "method")};
    const bool document_text{
        method && (*method == "textDocument/didOpen" || *method == "textDocument/didChange")};
    if (!document_text) { return json::parse_client_head(body); }
    json head{{"method", *method}};
    json document = json::object();
    if (auto uri{value_after(body, "uri")}) { document.set("uri", std::move(*uri)); }
    if (auto version{value_after(body, "version")}) {
        document.set("version", std::move(*version));
    }
    head.set("params", {{"textDocument", std::move(document)}});
    return head;
}

auto client_record::client_sent(std::string frame, json_view head) -> void {
    const auto method{head.value("method", "")};
    const auto uri{head.member("params").member("textDocument").value("uri", std::string{})};
    if (head.contains("id") && head.contains("method") && method != "initialize") {
        const std::scoped_lock lock{pending_mutex_};
        pending_.emplace_back(head);
    }
    if (method == "initialize") {
        initialize_ = frame;
    } else if (method == "initialized") {
        initialized_ = true;
    } else if (method == "workspace/didChangeConfiguration" ||
               method == "workspace/didChangeWorkspaceFolders" || method == "$/setTrace") {
        notifications_.push_back(frame);
    } else if (method == "textDocument/didOpen") {
        if (!documents_.contains(uri)) { document_order_.push_back(uri); }
        documents_.insert_or_assign(uri, document{.frames = {frame}});
    } else if (method == "textDocument/didChange") {
        if (const auto held{documents_.find(uri)}; held != documents_.end()) {
            // A change of the whole text replaces those before it, which an empty one doesn't
            auto&      frames{held->second.frames};
            const bool whole_text{!frame.contains(R"("range":)") && frame.contains(R"("text":)")};
            if (whole_text) { frames.resize(1); }
            frames.push_back(frame);
            compact(held->second);
        }
    } else if (method == "textDocument/didClose") {
        documents_.erase(uri);
        std::erase(document_order_, uri);
    }
    // A large message is remembered by its head, so a crash report stays small
    if (frame.size() > SCANNED_BYTES) {
        json summary{head};
        summary.set("bytes", frame.size());
        recent_.push_back(summary.dump());
    } else {
        recent_.push_back(std::move(frame));
    }
    if (recent_.size() > RECENT_MESSAGES) { recent_.pop_front(); }
}

auto client_record::server_sent(json_view head) -> void {
    if (!is_response(head)) { return; }
    const auto             id{head.member("id")};
    const std::scoped_lock lock{pending_mutex_};
    std::erase_if(pending_, [&](const json& request) { return request.member("id") == id; });
}

auto client_record::forget_pending() -> void {
    const std::scoped_lock lock{pending_mutex_};
    pending_.clear();
}

auto client_record::current(const document& doc) -> document_text {
    document_text out{.version = 0, .text = {}};
    for (const auto& frame : doc.frames) {
        const auto message{json::parse(frame)};
        if (!message) { continue; }
        const auto params{message->member("params")};
        const auto text_document{params.member("textDocument")};
        out.version = text_document.value("version", out.version);
        if (message->member("method") == "textDocument/didOpen") {
            out.text = text_document.value("text", "");
        } else if (auto changed{apply_content_changes(std::move(out.text),
                                                      params.member("contentChanges"))}) {
            out.text = std::move(*changed);
        }
    }
    return out;
}

auto client_record::compact(document& doc) -> void {
    constexpr usize MOST_FRAMES{64};
    if (doc.frames.size() <= MOST_FRAMES) { return; }
    const auto now{current(doc)};
    const auto uri{
        client_head(doc.frames.front())
            .transform([](const json& head) {
                return head.member("params").member("textDocument").value("uri", std::string{});
            })
            .value_or(std::string{})};
    const json opened{{"jsonrpc", "2.0"},
                      {"method", "textDocument/didOpen"},
                      {"params",
                       {{"textDocument",
                         {{"uri", uri},
                          {"languageId", "ghoti"},
                          {"version", now.version},
                          {"text", now.text}}}}}};
    doc.frames = {opened.dump()};
}

auto client_record::replay() const -> std::vector<std::string> {
    std::vector<std::string> out;
    auto                     initialize{initialize_ ? json::parse(*initialize_) : stdx::none};
    if (!initialize) { return out; }
    initialize->set("id", std::string{REPLAYED_INITIALIZE});
    out.push_back(initialize->dump());
    if (!initialized_) { return out; }
    out.push_back(
        json{{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", json::object()}}.dump());
    out.insert(out.end(), notifications_.begin(), notifications_.end());
    for (const auto& uri : document_order_) {
        const auto& frames{documents_.at(uri).frames};
        out.insert(out.end(), frames.begin(), frames.end());
    }
    return out;
}

auto client_record::pending() const -> std::vector<json> {
    const std::scoped_lock lock{pending_mutex_};
    return pending_;
}

auto client_record::report(stdx::option<u32> exit_code) const -> json {
    auto recent = json::array();
    for (const auto& frame : recent_) {
        auto message{json::parse(frame)};
        recent.push_back(message ? std::move(*message) : json{frame});
    }
    auto documents = json::object();
    for (const auto& uri : document_order_) {
        const auto doc{current(documents_.at(uri))};
        documents.set(uri, {{"version", doc.version}, {"text", doc.text}});
    }
    return {{"exitCode", exit_code ? json{*exit_code} : json{nullptr}},
            {"recentMessages", std::move(recent)},
            {"documents", std::move(documents)}};
}

} // namespace ghoti::lsp

namespace ghoti::cmd {

namespace {

// How many crashes within `CRASH_WINDOW` the supervisor restarts the server through
constexpr usize                CRASH_LIMIT{3};
constexpr std::chrono::seconds CRASH_WINDOW{120};

// A running server and the thread passing its stderr on
struct server_child {
    stdx::box<piped_process> process;
    std::jthread             drain;
};

[[nodiscard]] auto notification(std::string_view method, lsp::json params) -> lsp::json {
    return lsp::json{{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}};
}

// Writes what the client and the server were doing when it crashed, returning where
[[nodiscard]] auto write_crash_report(const lsp::json& report)
    -> stdx::option<std::filesystem::path> {
    std::error_code ec;
    const auto      dir{std::filesystem::temp_directory_path(ec)};
    if (ec) { return stdx::none; }
    const auto    now{std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())};
    auto          path{dir / fmt::format("ghoti-lsp-crash-{:%Y%m%d-%H%M%S}.json", now)};
    std::ofstream file{path};
    if (!file) { return stdx::none; }
    file << report.dump();
    return path;
}

} // namespace

auto lsp_supervisor::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
#if GHOTI_WINDOWS
    win32::set_binary_stdio();
#endif
    std::cin.tie(nullptr);

    const auto spawn{[this] {
        std::vector<std::string> argv{self_exe_path().string(), "lsp", "--supervised"};
        argv.insert(argv.end(), server_args_.begin(), server_args_.end());
        server_child child{.process = stdx::make_box<piped_process>(mock_argv{std::move(argv)}),
                           .drain   = {}};
        child.drain = std::jthread{[&stream = child.process->stderr_stream(), this] {
            for (std::string line; std::getline(stream, line);) { error_stream_ << line << '\n'; }
        }};
        return child;
    }};

    // The client's reader and this thread share the record and the server it writes to
    std::mutex         shared;
    std::mutex         output; // stdout, which both threads write
    lsp::client_record record;
    server_child       child{spawn()};
    bool               exiting{false};
    bool               client_closed{false};
    const std::jthread reader{[&] {
        while (true) {
            auto                   frame{lsp::read_frame(std::cin, error_stream_)};
            const auto             head{frame ? lsp::client_head(*frame) : stdx::none};
            const std::scoped_lock lock{shared};
            if (frame && !head) {
                const std::scoped_lock out{output};
                lsp::write_message(
                    std::cout,
                    lsp::json{{"jsonrpc", "2.0"},
                              {"id", nullptr},
                              {"error",
                               {{"code", std::to_underlying(lsp::error_code::PARSE_ERROR)},
                                {"message", "parse error"}}}});
                continue;
            }
            if (!frame) {
                // The server reads the client's end as its own
                client_closed = true;
                child.process->close_stdin();
                return;
            }
            const bool exit{head->member("method") == "exit"};
            lsp::write_frame(child.process->stdin_stream(), *frame);
            record.client_sent(std::move(*frame), *head);
            if (exit) {
                exiting = true;
                return;
            }
        }
    }};

    std::deque<std::chrono::steady_clock::time_point> crashes;
    while (true) {
        // Passed on as it came, read only as far as its `id` and `method`
        auto frame{lsp::read_frame(child.process->stdout_stream(), error_stream_)};
        if (frame) {
            const auto head{lsp::server_head(*frame)};
            if (head &&
                head->member("id") == std::string{lsp::client_record::REPLAYED_INITIALIZE}) {
                continue;
            }
            if (head) { record.server_sent(*head); }
            const std::scoped_lock out{output};
            lsp::write_frame(std::cout, *frame);
            continue;
        }

        // The server is gone: it exited as asked, or it crashed
        const auto             code{child.process->close_stdin_and_wait()};
        const std::scoped_lock lock{shared, output};
        if (exiting || client_closed) {
            if (code.value_or(1) == 0) { return {}; }
            return stdx::err{static_cast<clap::error>(code.value_or(1))};
        }

        const auto where{write_crash_report(record.report(code))};
        for (const auto& request : record.pending()) {
            lsp::write_message(
                std::cout,
                lsp::json{{"jsonrpc", "2.0"},
                          {"id", lsp::json{request.member("id")}},
                          {"error",
                           {{"code", std::to_underlying(lsp::error_code::REQUEST_FAILED)},
                            {"message", "the ghoti language server crashed"}}}});
        }
        record.forget_pending();

        const auto now{std::chrono::steady_clock::now()};
        while (!crashes.empty() && now - crashes.front() > CRASH_WINDOW) { crashes.pop_front(); }
        crashes.push_back(now);
        const auto saved{where ? fmt::format(" What it was doing is saved in {}.", where->string())
                               : std::string{}};
        if (crashes.size() > CRASH_LIMIT) {
            lsp::write_message(
                std::cout,
                notification("window/showMessage",
                             {{"type", std::to_underlying(lsp::message_type::ERROR)},
                              {"message",
                               fmt::format("The ghoti language server keeps crashing, so it was "
                                           "stopped. Restart it once the code that crashes it is "
                                           "changed.{}",
                                           saved)}}));
            // The client's reader may be waiting on its next message, so it isn't waited for
            std::cout.flush();
            std::_Exit(1);
        }
        lsp::write_message(
            std::cout,
            notification(
                "window/showMessage",
                {{"type", std::to_underlying(lsp::message_type::WARNING)},
                 {"message",
                  fmt::format("The ghoti language server crashed and was restarted.{}", saved)}}));

        // The old server's stderr is read to its end before the server it belongs to goes
        child.drain = std::jthread{};
        child       = spawn();
        for (const auto& replayed : record.replay()) {
            lsp::write_frame(child.process->stdin_stream(), replayed);
        }
    }
}

} // namespace ghoti::cmd
