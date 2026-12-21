#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/lsp/diagnostic_reports.hh"
#include "driver/cmd/lsp/json.hh"
#include "helpers/lsp_session.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view BROKEN{"pub const bad: i32 = true;\n"};
constexpr std::string_view CLEAN{"pub const good: i32 = 1;\n"};

// A client that asks for its diagnostics and says it asks again when told to
[[nodiscard]] auto pulling_client() -> lsp::json {
    return {
        {"textDocument", {{"diagnostic", {{"dynamicRegistration", false}}}}},
        {"workspace", {{"diagnostics", {{"refreshSupport", true}}}}},
    };
}

} // namespace

TEST_CASE("diagnostic reports name an id that changes only when a file's diagnostics do") {
    lsp::diagnostic_reports reports;
    const auto              one = lsp::json::array({lsp::json{{"message", "first"}}});
    const auto              two = lsp::json::array({lsp::json{{"message", "second"}}});

    // A file with nothing wrong and nothing reported before changes nothing
    CHECK_FALSE(reports.record("a", "a.gh", lsp::json::array(), stdx::none));
    CHECK(reports.record("a", "a.gh", lsp::json{one.view()}, stdx::none));
    CHECK_FALSE(reports.record("a", "a.gh", lsp::json{one.view()}, stdx::none));

    const auto full = reports.document_report("a", stdx::none);
    CHECK(full.value("kind", "") == "full");
    CHECK(full.member("items").size() == 1);
    const auto id{full.value("resultId", "")};
    CHECK(reports.document_report("a", id).value("kind", "") == "unchanged");

    CHECK(reports.record("a", "a.gh", lsp::json{two.view()}, stdx::none));
    const auto changed = reports.document_report("a", id);
    CHECK(changed.value("kind", "") == "full");
    CHECK(changed.value("resultId", "") != id);

    // A file never reported on has no diagnostics, under an id of its own
    const auto unknown = reports.document_report("b", stdx::none);
    CHECK(unknown.value("kind", "") == "full");
    CHECK(unknown.member("items").empty());
}

TEST_CASE("ghoti lsp answers a document's diagnostics when asked, and pushes none to that client") {
    const auto  uri{lsp_session::document_uri("pulled.gh")};
    lsp_session session{{.capabilities = pulling_client()}};
    session.send_open(uri, BROKEN);
    const lsp::json document{{"textDocument", {{"uri", uri}}}};

    const auto first = session.request("textDocument/diagnostic", lsp::json{document.view()});
    const auto report{first.member("result")};
    INFO(first.dump());
    CHECK(report.value("kind", "") == "full");
    REQUIRE(report.member("items").size() == 1);
    CHECK(session.publications(uri) == 0);

    // Asked again with the id it was given, nothing has changed
    auto again = lsp::json{document.view()};
    again.set("previousResultId", report.value("resultId", ""));
    const auto same = session.request("textDocument/diagnostic", lsp::json{again.view()});
    CHECK(same.member("result").value("kind", "") == "unchanged");

    // A fix is a new report, and the client is told its diagnostics are out of date
    session.send_change(uri, CLEAN);
    const auto fixed = session.request("textDocument/diagnostic", lsp::json{again.view()});
    CHECK(fixed.member("result").value("kind", "") == "full");
    CHECK(fixed.member("result").member("items").empty());
    CHECK(std::ranges::contains(session.server_requests(), "workspace/diagnostic/refresh"));
    CHECK(session.publications(uri) == 0);
}

TEST_CASE(
    "ghoti lsp answers the workspace's diagnostics, and holds the next ask until one changes") {
    tempdir dir{"pull_workspace"};
    dir.write("closed.gh", BROKEN);
    dir.write("fine.gh", CLEAN);
    lsp_session session{{.capabilities = pulling_client(), .workspace = dir.path}};
    const auto  opened{path_utils::path_to_uri(dir.path / "opened.gh")};
    session.send_open(opened, CLEAN);

    // Every file with something to report, the ones not open included
    const auto first =
        session.request("workspace/diagnostic", {{"previousResultIds", lsp::json::array()}});
    const auto items{first.member("result").member("items")};
    INFO(first.dump());
    REQUIRE(items.size() == 1);
    const auto closed{
        path_utils::path_to_uri(std::filesystem::weakly_canonical(dir.path / "closed.gh"))};
    CHECK(items[0].value("uri", "") == closed);
    CHECK(items[0].value("kind", "") == "full");
    CHECK(items[0].member("items").size() == 1);

    // Asked with that id the request waits, and an edit that breaks a file answers it
    const lsp::json held{{"uri", items[0].value("uri", "")},
                         {"value", items[0].value("resultId", "")}};
    const lsp::json previous{{"previousResultIds", lsp::json::array({held})}};
    const auto waiting{session.send_request("workspace/diagnostic", lsp::json{previous.view()})};
    DISCARD(session.request(
        "textDocument/hover",
        {{"textDocument", {{"uri", opened}}}, {"position", {{"line", 0}, {"character", 0}}}}));
    CHECK_FALSE(session.has_response(waiting));

    session.send_change(opened, BROKEN);
    const auto answered = session.await_response(waiting);
    INFO(answered.dump());
    std::vector<std::string> kinds;
    for (const auto& item : answered.member("result").member("items")) {
        kinds.emplace_back(item.value("kind", "") + " " +
                           std::filesystem::path{item.value("uri", "")}.filename().string());
    }
    std::ranges::sort(kinds);
    CHECK(kinds == std::vector<std::string>{"full opened.gh", "unchanged closed.gh"});
}

TEST_CASE("ghoti lsp follows files created, changed and deleted outside the editor") {
    tempdir     dir{"watched_files"};
    lsp_session session{
        {.capabilities = {{"workspace",
                           {{"didChangeWatchedFiles", {{"dynamicRegistration", true}}}}}},
         .workspace    = dir.path}};
    const auto opened{path_utils::path_to_uri(dir.path / "opened.gh")};
    session.open(opened, CLEAN);
    CHECK(std::ranges::contains(session.server_requests(), "client/registerCapability"));

    const auto added{path_utils::path_to_uri(dir.path / "added.gh")};
    const auto changes{[&](std::string_view uri, i32 type) {
        const lsp::json change{{"uri", uri}, {"type", type}};
        return lsp::json{{"changes", lsp::json::array({change})}};
    }};

    // A file made on disk is analyzed, though nothing imports it
    dir.write("added.gh", BROKEN);
    session.notify("workspace/didChangeWatchedFiles", changes(added, 1));
    session.await_diagnostics(added);
    CHECK(session.diagnostics(added).size() == 1);

    // Fixed on disk, its diagnostics go
    dir.write("added.gh", CLEAN);
    session.expect_diagnostics(added);
    session.notify("workspace/didChangeWatchedFiles", changes(added, 2));
    session.await_diagnostics(added);
    CHECK(session.diagnostics(added).empty());

    // Broken again and then deleted, they go with it
    dir.write("added.gh", BROKEN);
    session.expect_diagnostics(added);
    session.notify("workspace/didChangeWatchedFiles", changes(added, 2));
    session.await_diagnostics(added);
    CHECK(session.diagnostics(added).size() == 1);
    std::filesystem::remove(dir.path / "added.gh");
    session.expect_diagnostics(added);
    session.notify("workspace/didChangeWatchedFiles", changes(added, 3));
    session.await_diagnostics(added);
    CHECK(session.diagnostics(added).empty());

    // A file under a folder the workspace scan skips is left alone
    std::filesystem::create_directories(dir.path / "zig-out");
    dir.write("zig-out/skipped.gh", BROKEN);
    const auto skipped{path_utils::path_to_uri(dir.path / "zig-out" / "skipped.gh")};
    session.notify("workspace/didChangeWatchedFiles", changes(skipped, 1));
    DISCARD(session.request("workspace/symbol", {{"query", ""}}));
    CHECK(session.publications(skipped) == 0);
}

} // namespace ghoti::tests
