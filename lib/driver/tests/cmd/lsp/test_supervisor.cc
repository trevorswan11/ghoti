#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/supervisor.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/env.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto method_of(const lsp::json& message) -> std::string {
    return message.value("method", "");
}

// Hands `message` to `record` as the frame it would come in
auto send(lsp::client_record& record, const lsp::json& message) -> void {
    auto       frame{message.dump()};
    const auto head = lsp::json::parse_client_head(frame);
    REQUIRE(head);
    record.client_sent(std::move(frame), *head);
}

// Each replayed frame, parsed
[[nodiscard]] auto replayed(const lsp::client_record& record) -> std::vector<lsp::json> {
    std::vector<lsp::json> out;
    for (const auto& frame : record.replay()) { out.push_back(*lsp::json::parse(frame)); }
    return out;
}

[[nodiscard]] auto change(std::string_view uri, i64 version, std::string_view text) -> lsp::json {
    return {{"jsonrpc", "2.0"},
            {"method", "textDocument/didChange"},
            {"params",
             {{"textDocument", {{"uri", uri}, {"version", version}}},
              {"contentChanges", lsp::json::array({{{"text", text}}})}}}};
}

} // namespace

TEST_CASE("The client record replays initialize, settings, folders and open documents") {
    lsp::client_record record;
    send(
        record,
        {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", lsp::json::object()}});
    send(record, {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "workspace/didChangeConfiguration"},
          {"params", {{"settings", nullptr}}}});
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "textDocument/didOpen"},
          {"params",
           {{"textDocument", {{"uri", "file:///a.gh"}, {"version", 1}, {"text", "abc"}}}}}});
    send(
        record,
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params", {{"textDocument", {{"uri", "file:///b.gh"}, {"version", 1}, {"text", "x"}}}}}});
    send(record, change("file:///a.gh", 2, "abcd"));
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "textDocument/didClose"},
          {"params", {{"textDocument", {{"uri", "file:///b.gh"}}}}}});

    const auto frames{replayed(record)};
    REQUIRE(frames.size() == 5);
    CHECK(method_of(frames[0]) == "initialize");
    CHECK(frames[0]["id"] == std::string{lsp::client_record::REPLAYED_INITIALIZE});
    CHECK(method_of(frames[1]) == "initialized");
    CHECK(method_of(frames[2]) == "workspace/didChangeConfiguration");
    CHECK(method_of(frames[3]) == "textDocument/didOpen");
    CHECK(method_of(frames[4]) == "textDocument/didChange");

    // A crash report holds each document's text as the changes left it
    const auto report = record.report(stdx::none);
    CHECK(report["documents"]["file:///a.gh"]["text"] == "abcd");
    CHECK(report["documents"]["file:///a.gh"]["version"] == 2);
    CHECK_FALSE(report["documents"].contains("file:///b.gh"));
}

TEST_CASE("The client record folds a document's many changes into one opening") {
    lsp::client_record record;
    send(
        record,
        {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", lsp::json::object()}});
    send(record, {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "textDocument/didOpen"},
          {"params", {{"textDocument", {{"uri", "file:///c.gh"}, {"version", 1}, {"text", ""}}}}}});
    for (i64 version{2}; version <= 70; ++version) {
        send(record, change("file:///c.gh", version, std::to_string(version)));
    }
    const auto frames{replayed(record)};
    REQUIRE(frames.size() < 2 + 70);
    CHECK(method_of(frames[2]) == "textDocument/didOpen");
    const auto report = record.report(stdx::none);
    CHECK(report["documents"]["file:///c.gh"]["text"] == "70");
    CHECK(report["documents"]["file:///c.gh"]["version"] == 70);
}

TEST_CASE("The client record keeps a document's edits through a change that changes nothing") {
    lsp::client_record record;
    const auto         ranged{[](i64 version, usize character, std::string_view text) -> lsp::json {
        const lsp::json at{{"line", 0}, {"character", character}};
        return {
            {"jsonrpc", "2.0"},
            {"method", "textDocument/didChange"},
            {"params",
             {{"textDocument", {{"uri", "file:///d.gh"}, {"version", version}}},
              {"contentChanges",
               lsp::json::array({{{"range", {{"start", at}, {"end", at}}}, {"text", text}}})}}}};
    }};
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "textDocument/didOpen"},
          {"params",
           {{"textDocument", {{"uri", "file:///d.gh"}, {"version", 1}, {"text", "ad"}}}}}});
    send(record, ranged(2, 1, "b"));
    // An editor may send a change that holds no edits, only a new version
    send(record,
         {{"jsonrpc", "2.0"},
          {"method", "textDocument/didChange"},
          {"params",
           {{"textDocument", {{"uri", "file:///d.gh"}, {"version", 3}}},
            {"contentChanges", lsp::json::array()}}}});
    send(record, ranged(4, 2, "c"));

    const auto report = record.report(stdx::none);
    CHECK(report["documents"]["file:///d.gh"]["text"] == "abcd");
    CHECK(report["documents"]["file:///d.gh"]["version"] == 4);

    // A change of the whole text still stands in for the edits before it
    send(record, change("file:///d.gh", 5, "whole"));
    const auto replaced = record.report(stdx::none);
    CHECK(replaced["documents"]["file:///d.gh"]["text"] == "whole");
}

TEST_CASE("A large document change is scanned for its method, uri and version") {
    const auto changed = change("file:///big.gh", 9, std::string(40'000, 'x') + R"(" "uri": )");
    const auto head    = lsp::client_head(changed.dump());
    REQUIRE(head);
    CHECK(head->member("method") == "textDocument/didChange");
    CHECK(head->member("params").member("textDocument").member("uri") == "file:///big.gh");
    CHECK(head->member("params").member("textDocument").member("version") == 9);
}

TEST_CASE("A server message is read only as far as its id") {
    const auto response = lsp::server_head(R"({"id":12,"jsonrpc":"2.0","result":[1,2,3]})");
    REQUIRE(response);
    CHECK(response->member("id") == 12);
    CHECK_FALSE(response->contains("method"));
    const auto request = lsp::server_head(
        R"({"id":"ghoti/request/1","jsonrpc":"2.0","method":"workspace/configuration","params":{}})");
    CHECK(request->member("method") == "workspace/configuration");
    const auto notification =
        lsp::server_head(R"({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics"})");
    CHECK_FALSE(notification->contains("id"));
    const auto failed = lsp::server_head(R"({"error":{"code":1},"id":4,"jsonrpc":"2.0"})");
    CHECK(failed->member("id") == 4);
}

TEST_CASE("The client record keeps the requests the server hasn't answered") {
    lsp::client_record record;
    send(record, {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "textDocument/hover"}});
    send(record, {{"jsonrpc", "2.0"}, {"id", 8}, {"method", "textDocument/definition"}});
    const auto answer = lsp::json::parse_top_level(R"({"jsonrpc":"2.0","id":7,"result":null})");
    record.server_sent(*answer);
    const auto pending{record.pending()};
    REQUIRE(pending.size() == 1);
    CHECK(pending[0]["id"] == 8);

    const auto report = record.report(3);
    CHECK(report["exitCode"] == 3);
    CHECK(report["recentMessages"].size() == 2);
}

TEST_CASE("ghoti lsp restarts a crashed server with the documents the client has open") {
    set_env("GHOTI_LSP_ALLOW_TEST_CRASH", "1");
    lsp_session session;
    set_env("GHOTI_LSP_ALLOW_TEST_CRASH", "");
    const auto uri{lsp_session::document_uri("supervisor_crash.gh")};
    session.open(uri, "pub const ${x}x: i32 = 5;\n");
    session.change(uri, "pub const ${x}x: i32 = 6;\n");

    // The request in flight when the server dies is failed, and the user is told
    const auto crashed = session.request("ghoti/crashForTest", lsp::json::object());
    CHECK(crashed.contains("error"));
    const auto shown = session.await_notification("window/showMessage");
    CHECK(read<std::string>(shown["message"]).starts_with("The ghoti language server crashed"));

    // The restarted server has the document as edited
    const auto hover = session.request("textDocument/hover", session.at(uri, "x"));
    CHECK(read<std::string>(hover["result"]["contents"]["value"]).contains("i32"));
    session.expect_diagnostics(uri);
    session.change(uri, "pub const x: i32 = true;\n");
    CHECK(session.diagnostics(uri).size() == 1);
}

} // namespace ghoti::tests
