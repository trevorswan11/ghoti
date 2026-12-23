#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

constexpr i64 ERROR{1};
constexpr i64 WARNING{2};

// The messages shown to the user, as `type: text`
[[nodiscard]] auto shown(const lsp_session& session) -> std::vector<std::string> {
    std::vector<std::string> out;
    for (const auto& params : session.notifications("window/showMessage")) {
        out.push_back(std::to_string(read<i64>(params["type"])) + ": " +
                      read<std::string>(params["message"]));
    }
    return out;
}

} // namespace

TEST_CASE("ghoti lsp tells the user when the file cap leaves some of the workspace out") {
    tempdir dir{"log_file_cap"};
    for (const auto* name : {"a.gh", "b.gh", "c.gh"}) { dir.write(name, "pub const x = 1;\n"); }
    lsp_session session{
        {.initialization_options = {{"workspace", {{"fileCap", 2}}}}, .workspace = dir.path}};
    session.open(path_utils::path_to_uri(dir.path / "a.gh"), "pub const x = 1;\n");
    const auto messages{shown(session)};
    REQUIRE(messages.size() == 1);
    CHECK(messages[0].starts_with(std::to_string(WARNING) + ": The workspace has more than 2"));

    // A workspace that only fills the cap says nothing
    lsp_session filled{
        {.initialization_options = {{"workspace", {{"fileCap", 3}}}}, .workspace = dir.path}};
    filled.open(path_utils::path_to_uri(dir.path / "a.gh"), "pub const x = 1;\n");
    CHECK(shown(filled).empty());
}

TEST_CASE("ghoti lsp tells the user when std or a library module can't be found") {
    lsp_session session{
        {.initialization_options = {{"stdPath", "C:/nowhere/std.gh"},
                                    {"modules", {{"gone", "C:/nowhere/gone.gh"}}}}}};
    session.open(lsp_session::document_uri("log_missing_std.gh"), "pub const x = 1;\n");
    const auto messages{shown(session)};
    REQUIRE(messages.size() == 2);
    CHECK(messages[0].starts_with(std::to_string(ERROR) + ": ghoti couldn't find its standard"));
    CHECK(messages[1].contains("'gone'"));
    // The same problem logs as well
    CHECK(session.notifications("window/logMessage").size() == 2);
}

TEST_CASE("ghoti lsp follows workspace folders added and removed") {
    tempdir       first{"log_folder_first"};
    const tempdir second{"log_folder_second"};
    first.write("fine.gh", "pub const x = 1;\n");
    second.write("broken.gh", "pub const y: i32 = true;\n");
    lsp_session session{{.workspace = first.path}};
    const auto  opened{path_utils::path_to_uri(first.path / "fine.gh")};
    session.open(opened, "pub const x = 1;\n");

    const auto broken{path_utils::path_to_uri(second.path / "broken.gh")};
    session.expect_diagnostics(broken);
    session.notify("workspace/didChangeWorkspaceFolders",
                   {{"event",
                     {{"added",
                       lsp::json::array(
                           {{{"uri", path_utils::path_to_uri(second.path)}, {"name", "second"}}})},
                      {"removed", lsp::json::array()}}}});
    session.await_diagnostics(broken);
    CHECK(session.diagnostics(broken).size() == 1);
}

TEST_CASE("ghoti lsp traces what it does once asked, and appends it to a log file") {
    tempdir     dir{"log_trace"};
    const auto  log_path{dir.path / "server.log"};
    lsp_session session{{.workspace = dir.path, .arguments = {"--log-file", log_path.string()}}};
    const auto  uri{path_utils::path_to_uri(dir.path / "traced.gh")};
    session.open(uri, "pub const x = 1;\n");
    CHECK(session.notifications("$/logTrace").empty());

    session.notify("$/setTrace", {{"value", "verbose"}});
    session.change(uri, "pub const x = 2;\n");
    const auto traced = session.await_notification("$/logTrace");
    CHECK(read<std::string>(traced["message"]).starts_with("analyzed revision"));

    session.shut_down();
    const std::ifstream file{log_path};
    std::stringstream   text;
    text << file.rdbuf();
    CHECK(text.str().contains("workspace scan found"));
    CHECK(text.str().contains("analyzed revision"));
}

} // namespace ghoti::tests
