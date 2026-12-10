#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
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

} // namespace

TEST_CASE("The client record replays initialize, settings, folders and open documents") {
    lsp::client_record record;
    record.client_sent(
        {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", lsp::json::object()}});
    record.client_sent(
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});
    record.client_sent({{"jsonrpc", "2.0"},
                        {"method", "workspace/didChangeConfiguration"},
                        {"params", {{"settings", nullptr}}}});
    record.client_sent(
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params",
          {{"textDocument", {{"uri", "file:///a.gh"}, {"version", 1}, {"text", "abc"}}}}}});
    record.client_sent(
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params", {{"textDocument", {{"uri", "file:///b.gh"}, {"version", 1}, {"text", "x"}}}}}});
    record.client_sent({{"jsonrpc", "2.0"},
                        {"method", "textDocument/didChange"},
                        {"params",
                         {{"textDocument", {{"uri", "file:///a.gh"}, {"version", 2}}},
                          {"contentChanges", lsp::json::array({{{"text", "abcd"}}})}}}});
    record.client_sent({{"jsonrpc", "2.0"},
                        {"method", "textDocument/didClose"},
                        {"params", {{"textDocument", {{"uri", "file:///b.gh"}}}}}});

    const auto replayed{record.replay()};
    REQUIRE(replayed.size() == 4);
    CHECK(method_of(replayed[0]) == "initialize");
    CHECK(replayed[0]["id"] == std::string{lsp::client_record::REPLAYED_INITIALIZE});
    CHECK(method_of(replayed[1]) == "initialized");
    CHECK(method_of(replayed[2]) == "workspace/didChangeConfiguration");
    CHECK(method_of(replayed[3]) == "textDocument/didOpen");
    CHECK(replayed[3]["params"]["textDocument"]["text"] == "abcd");
    CHECK(replayed[3]["params"]["textDocument"]["version"] == 2);
}

TEST_CASE("The client record keeps the requests the server hasn't answered") {
    lsp::client_record record;
    record.client_sent({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "textDocument/hover"}});
    record.client_sent({{"jsonrpc", "2.0"}, {"id", 8}, {"method", "textDocument/definition"}});
    const lsp::json answer{{"jsonrpc", "2.0"}, {"id", 7}, {"result", nullptr}};
    record.server_sent(answer);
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
