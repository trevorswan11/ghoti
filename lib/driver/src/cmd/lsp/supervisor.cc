#include "driver/cmd/lsp/supervisor.hh"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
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

} // namespace

auto client_record::client_sent(const json& message) -> void {
    recent_.push_back(message);
    if (recent_.size() > RECENT_MESSAGES) { recent_.pop_front(); }

    const auto method{message.value("method", "")};
    const auto params{message.member("params")};
    const auto uri{params.member("textDocument").value("uri", std::string{})};
    if (method == "initialize") {
        initialize_ = message;
    } else if (method == "initialized") {
        initialized_ = true;
    } else if (method == "workspace/didChangeConfiguration" ||
               method == "workspace/didChangeWorkspaceFolders" || method == "$/setTrace") {
        notifications_.push_back(message);
    } else if (method == "textDocument/didOpen") {
        const auto doc{params.member("textDocument")};
        if (!documents_.contains(uri)) { document_order_.push_back(uri); }
        documents_.insert_or_assign(
            uri, document{.version = doc.value("version", i64{0}), .text = doc.value("text", "")});
    } else if (method == "textDocument/didChange") {
        if (const auto held{documents_.find(uri)}; held != documents_.end()) {
            if (auto text{
                    apply_content_changes(held->second.text, params.member("contentChanges"))}) {
                held->second.text = std::move(*text);
            }
            held->second.version = params.member("textDocument").value("version", i64{0});
        }
    } else if (method == "textDocument/didClose") {
        documents_.erase(uri);
        std::erase(document_order_, uri);
    }
    if (message.contains("id") && message.contains("method") && method != "initialize") {
        pending_.push_back(message);
    }
}

auto client_record::server_sent(json_view message) -> void {
    if (!is_response(message)) { return; }
    const auto id{message.member("id")};
    std::erase_if(pending_, [&](const json& request) { return request.member("id") == id; });
}

auto client_record::replay() const -> std::vector<json> {
    std::vector<json> out;
    if (!initialize_) { return out; }
    auto initialize = *initialize_;
    initialize.set("id", std::string{REPLAYED_INITIALIZE});
    out.push_back(std::move(initialize));
    if (!initialized_) { return out; }
    out.push_back(json{{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", json::object()}});
    for (const auto& notification : notifications_) { out.push_back(notification); }
    for (const auto& uri : document_order_) {
        const auto& doc{documents_.at(uri)};
        out.push_back(json{{"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {"params",
                            {{"textDocument",
                              {{"uri", uri},
                               {"languageId", "ghoti"},
                               {"version", doc.version},
                               {"text", doc.text}}}}}});
    }
    return out;
}

auto client_record::pending() const -> std::vector<json> { return pending_; }

auto client_record::report(stdx::option<u32> exit_code) const -> json {
    auto recent = json::array();
    for (const auto& message : recent_) { recent.push_back(message); }
    auto documents = json::object();
    for (const auto& uri : document_order_) {
        const auto& doc{documents_.at(uri)};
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
    const auto    path{dir / fmt::format("ghoti-lsp-crash-{:%Y%m%d-%H%M%S}.json", now)};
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
            auto                   message{lsp::read_framed_message(std::cin, error_stream_)};
            const std::scoped_lock lock{shared};
            if (!message) {
                if (message.error() == lsp::read_failure::INVALID_JSON) {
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
                // The server reads the client's end as its own
                client_closed = true;
                child.process->close_stdin();
                return;
            }
            record.client_sent(*message);
            lsp::write_message(child.process->stdin_stream(), *message);
            if (message->member("method") == "exit") {
                exiting = true;
                return;
            }
        }
    }};

    std::deque<std::chrono::steady_clock::time_point> crashes;
    while (true) {
        auto message{lsp::read_framed_message(child.process->stdout_stream(), error_stream_)};
        if (message) {
            if (message->member("id") == std::string{lsp::client_record::REPLAYED_INITIALIZE}) {
                continue;
            }
            {
                const std::scoped_lock lock{shared};
                record.server_sent(*message);
            }
            const std::scoped_lock out{output};
            lsp::write_message(std::cout, *message);
            continue;
        }
        if (message.error() == lsp::read_failure::INVALID_JSON) { continue; }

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
            std::quick_exit(1);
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
            lsp::write_message(child.process->stdin_stream(), replayed);
        }
    }
}

} // namespace ghoti::cmd
