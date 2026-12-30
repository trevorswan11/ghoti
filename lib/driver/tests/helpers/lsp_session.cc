#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/unicode.hh"

namespace ghoti::tests {

namespace {

// A document as the server names it: its URI's canonical path, whatever URI the test wrote
[[nodiscard]] auto document_key(std::string_view uri) -> std::string {
    const auto path{path_utils::uri_to_path(uri)};
    if (!path) { return std::string{uri}; }
    std::error_code ec;
    const auto      canonical{std::filesystem::weakly_canonical(*path, ec)};
    return path_utils::display(ec ? *path : canonical);
}

} // namespace

lsp_session::lsp_session() : lsp_session{options{}} {}

namespace {

// `ghoti lsp` with `opts`' debounce and arguments
[[nodiscard]] auto server_argv(lsp_session::options& opts) -> std::vector<std::string> {
    std::vector<std::string> argv{opts.binary.value_or(ghoti_binary_path()).string(),
                                  "lsp",
                                  "--debounce-ms",
                                  std::move(opts.debounce_ms)};
    argv.insert(argv.end(), opts.arguments.begin(), opts.arguments.end());
    return argv;
}

} // namespace

lsp_session::lsp_session(options opts)
    : proc_{stdx::make_box<piped_process>(mock_argv{server_argv(opts)})}, stderr_reader_{[this] {
          // The last of the log is what says why a server stopped
          constexpr usize KEPT{64UZ * 1'024};
          for (std::string line; std::getline(proc_->stderr_stream(), line);) {
              const std::scoped_lock lock{stderr_mutex_};
              stderr_tail_ += line;
              stderr_tail_ += '\n';
              if (stderr_tail_.size() > 2 * KEPT) {
                  stderr_tail_.erase(0, stderr_tail_.size() - KEPT);
              }
          }
      }} {
    REQUIRE(proc_->is_running());
    configuration_ = std::move(opts.configuration);
    if (!opts.initialize) { return; }

    lsp::json params{{"processId", nullptr}, {"capabilities", std::move(opts.capabilities)}};
    // A busy machine can take long enough to be stopped, after which no diagnostics would come
    if (opts.initialization_options.is_null()) {
        opts.initialization_options = lsp::json::object();
    }
    if (!opts.initialization_options.contains("analysisTimeoutSeconds")) {
        opts.initialization_options.set("analysisTimeoutSeconds", 0);
    }
    params.set("initializationOptions", std::move(opts.initialization_options));
    if (opts.workspace) {
        params.set("workspaceFolders",
                   lsp::json::array({{{"uri", path_utils::path_to_uri(*opts.workspace)},
                                      {"name", "workspace"}}}));
    }
    const auto response = request("initialize", std::move(params));
    REQUIRE(response.contains("result"));
    notify("initialized", lsp::json::object());
}

lsp_session::~lsp_session() {
    if (shut_down_) { return; }
    send({{"jsonrpc", "2.0"}, {"id", next_id_}, {"method", "shutdown"}});
    // Read up to the response, so the server never blocks writing what came before it
    while (const auto message = lsp::read_message(proc_->stdout_stream(), std::cerr)) {
        if (message->member("id") == next_id_) { break; }
    }
    notify("exit", lsp::json::object());
    DISCARD(proc_->close_stdin_and_wait());
}

auto lsp_session::document_uri(std::string_view name) -> std::string {
    return path_utils::path_to_uri(
        std::filesystem::weakly_canonical(std::filesystem::temp_directory_path() / name));
}

auto lsp_session::open(std::string_view uri, std::string_view marked_text) -> void {
    expect_diagnostics(uri);
    send_open(uri, marked_text);
    await_diagnostics(uri);
}

auto lsp_session::send_open(std::string_view uri, std::string_view marked_text) -> void {
    versions_.insert_or_assign(std::string{uri}, 1);
    notify(
        "textDocument/didOpen",
        {{"textDocument",
          {{"uri", uri}, {"languageId", "ghoti"}, {"version", 1}, {"text", unmark(marked_text)}}}});
}

auto lsp_session::change(std::string_view uri, std::string_view marked_text) -> void {
    send_change(uri, marked_text);
    await_diagnostics(uri);
}

auto lsp_session::send_change(std::string_view uri, std::string_view marked_text) -> void {
    const auto version{++versions_[std::string{uri}]};
    expect_diagnostics(uri);
    notify("textDocument/didChange",
           {{"textDocument", {{"uri", uri}, {"version", version}}},
            {"contentChanges", lsp::json::array({{{"text", unmark(marked_text)}}})}});
}

auto lsp_session::position(std::string_view marker) const -> lsp::json {
    const auto found{markers_.find(std::string{marker})};
    REQUIRE(found != markers_.end());
    return found->second;
}

auto lsp_session::at(std::string_view uri, std::string_view marker, lsp::json extra) const
    -> lsp::json {
    extra.set("textDocument", {{"uri", uri}});
    extra.set("position", position(marker));
    return extra;
}

auto lsp_session::request(std::string_view method, lsp::json params) -> lsp::json {
    return await_response(send_request(method, std::move(params)));
}

auto lsp_session::send_request(std::string_view method, lsp::json params) -> i64 {
    const auto id{next_id_++};
    send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
    return id;
}

auto lsp_session::has_response(i64 id) const -> bool { return answered_.contains(id); }

auto lsp_session::request(std::string_view method) -> lsp::json {
    const auto id{next_id_++};
    send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}});
    return await_response(id);
}

auto lsp_session::notify(std::string_view method, lsp::json params) -> void {
    send({{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}

auto lsp_session::diagnostics(std::string_view uri) const -> lsp::json {
    const auto found{diagnostics_.find(document_key(uri))};
    return found == diagnostics_.end() ? lsp::json{} : found->second;
}

auto lsp_session::published_version(std::string_view uri) const -> stdx::option<i64> {
    const auto found{published_versions_.find(document_key(uri))};
    if (found == published_versions_.end()) { return stdx::none; }
    return found->second;
}

auto lsp_session::publications(std::string_view uri) const -> usize {
    const auto found{published_.find(document_key(uri))};
    return found == published_.end() ? 0 : found->second;
}

auto lsp_session::shut_down() -> stdx::option<u32> {
    shut_down_ = true;
    DISCARD(request("shutdown"));
    notify("exit", lsp::json::object());
    return proc_->close_stdin_and_wait();
}

auto lsp_session::server_log() const -> std::string {
    const std::scoped_lock lock{stderr_mutex_};
    return stderr_tail_;
}

auto lsp_session::read_next() -> lsp::json {
    auto message = lsp::read_message(proc_->stdout_stream(), std::cerr);
    if (!message) { FAIL("the server closed its output; its log ends:\n" << server_log()); }
    return std::move(*message);
}

auto lsp_session::send(const lsp::json& message) -> void {
    lsp::write_message(proc_->stdin_stream(), message);
}

auto lsp_session::await_response(i64 id) -> lsp::json {
    while (true) {
        if (const auto kept{responses_.find(id)}; kept != responses_.end()) {
            auto response = std::move(kept->second);
            responses_.erase(kept);
            return response;
        }
        auto message = read_next();
        if (const auto answered{message["id"].get_as_opt<i64>()}) {
            INFO("a second response to request " << *answered);
            REQUIRE(answered_.insert(*answered).second);
            responses_.insert_or_assign(*answered, std::move(message));
            continue;
        }
        keep(message);
    }
}

auto lsp_session::await_diagnostics(std::string_view uri) -> void {
    // A response read since the text changed may have been preceded by them already
    const auto key{document_key(uri)};
    while (published_[key] <= awaited_[key]) { keep(read_next()); }
}

auto lsp_session::notifications(std::string_view method) const -> std::vector<lsp::json> {
    std::vector<lsp::json> out;
    for (const auto& [sent, params] : notifications_) {
        if (sent == method) { out.push_back(params); }
    }
    return out;
}

auto lsp_session::await_notification(std::string_view method) -> lsp::json {
    while (notifications(method).empty()) { keep(read_next()); }
    return notifications(method).back();
}

auto lsp_session::expect_diagnostics(std::string_view uri) -> void {
    const auto key{document_key(uri)};
    awaited_.insert_or_assign(key, published_[key]);
}

auto lsp_session::keep(const lsp::json& notification) -> void {
    if (notification.contains("id") && notification.contains("method")) {
        server_requests_.emplace_back(notification.value("method", ""));
    } else if (notification.contains("method")) {
        notifications_.emplace_back(notification.value("method", ""),
                                    lsp::json{notification["params"]});
    }
    if (notification.member("method") == "workspace/configuration") {
        auto       sections = lsp::json::array();
        const auto items{notification["params"]["items"]};
        for (usize i{0}; i < items.size(); ++i) { sections.push_back(configuration_); }
        send({{"jsonrpc", "2.0"}, {"id", notification["id"]}, {"result", std::move(sections)}});
        return;
    }
    if (notification.member("method") == "window/workDoneProgress/create") {
        send({{"jsonrpc", "2.0"}, {"id", notification["id"]}, {"result", nullptr}});
        return;
    }
    if (notification.member("method") == "$/progress") {
        progress_.emplace_back(notification["params"]["value"].value("kind", ""));
        return;
    }
    if (notification.member("method") != "textDocument/publishDiagnostics") { return; }
    const auto params{notification["params"]};
    const auto key{document_key(read<std::string>(params["uri"]))};
    ++published_[key];
    diagnostics_.insert_or_assign(key, lsp::json{params["diagnostics"]});
    if (const auto version{params["version"].get_as_opt<i64>()}) {
        published_versions_.insert_or_assign(key, *version);
    } else {
        published_versions_.erase(key);
    }
}

auto lsp_session::unmark(std::string_view marked_text) -> std::string {
    std::string text;
    usize       line{0};
    usize       line_start{0};
    for (usize i{0}; i < marked_text.size(); ++i) {
        const auto c{marked_text[i]};
        // `${name}` sits right before a word, `$name` before anything else
        const auto braced{c == '$' && i + 1 < marked_text.size() && marked_text[i + 1] == '{'};
        if (braced ||
            (c == '$' && i + 1 < marked_text.size() && string_utils::is_word(marked_text[i + 1]))) {
            const auto start{i + (braced ? 2 : 1)};
            auto       end{start};
            while (end < marked_text.size() && string_utils::is_word(marked_text[end])) { ++end; }
            const auto column{utf16_length(stdx::string::substr(text, line_start))};
            markers_.insert_or_assign(
                std::string{stdx::string::substr(marked_text, start, end - start)},
                lsp::json{{"line", line}, {"character", column}});
            i = braced ? end : end - 1;
            continue;
        }
        text += c;
        if (c == '\n') {
            ++line;
            line_start = text.size();
        }
    }
    return text;
}

} // namespace ghoti::tests
