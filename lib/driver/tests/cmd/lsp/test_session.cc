#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "catch2/catch_message.hpp"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("session_rename.gh")};

constexpr std::string_view RENAME_SOURCE{
    "const ${box_decl}Box = struct { w: i32 };\n"
    "pub const ${add_decl}add = fn(a: i32, b: i32): i32 { return a + b; };\n"
    "pub const main = ${keyword}fn(): i32 {\n"
    "    let ${total_decl}total: i32 = ${add_use}add(1, 2);\n"
    "    let bx: ${box_use}Box = Box{ .w = ${total_use}total };\n"
    "    return bx.${field_use}w;\n"
    "};\n"};

[[nodiscard]] auto error_code(lsp::json_view response) -> lsp::error_code {
    return static_cast<lsp::error_code>(response.member("error").value("code", i32{0}));
}

[[nodiscard]] auto error_message(lsp::json_view response) -> std::string {
    return response.member("error").value("message", "");
}

} // namespace

TEST_CASE("ghoti lsp refuses requests before initialize and after shutdown") {
    lsp_session session{{.initialize = false}};
    const auto  early = session.request("workspace/symbol", {{"query", ""}});
    CHECK(error_code(early) == lsp::error_code::SERVER_NOT_INITIALIZED);

    // A notification before `initialize` is dropped, not answered
    session.notify(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", URI}, {"languageId", "ghoti"}, {"version", 1}, {"text", ""}}}});
    const auto init = session.request("initialize", {{"capabilities", lsp::json::object()}});
    CHECK(init.contains("result"));

    const auto shutdown = session.request("shutdown");
    CHECK(shutdown["result"].is_null());
    const auto late = session.request("workspace/symbol", {{"query", ""}});
    CHECK(error_code(late) == lsp::error_code::INVALID_REQUEST);
    CHECK(session.shut_down() == 0);
}

TEST_CASE("ghoti lsp answers malformed parameters with InvalidParams") {
    lsp_session session;
    session.open(URI, "pub const ${x}x = 5;\n");

    CHECK(
        error_code(session.request("textDocument/hover", {{"position", session.position("x")}})) ==
        lsp::error_code::INVALID_PARAMS);
    CHECK(error_code(session.request(
              "textDocument/hover",
              {{"textDocument", {{"uri", 5}}}, {"position", session.position("x")}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/hover",
                                     {{"textDocument", {{"uri", URI}}},
                                      {"position", {{"line", 0.5}, {"character", 10}}}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/hover",
                                     {{"textDocument", {{"uri", URI}}},
                                      {"position", {{"line", -1}, {"character", 10}}}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_code(session.request("workspace/symbol", {{"query", 5}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/rename", session.at(URI, "x"))) ==
          lsp::error_code::INVALID_PARAMS);
    const auto untitled = lsp::json::array(
        {lsp::json{{"data", {{"fixes", lsp::json::array({lsp::json{{"title", 5}}})}}}}});
    CHECK(error_code(
              session.request("textDocument/codeAction",
                              session.at(URI, "x", {{"context", {{"diagnostics", untitled}}}}))) ==
          lsp::error_code::INVALID_PARAMS);

    // A malformed change is dropped, leaving the document as it was
    session.notify("textDocument/didChange",
                   {
                       {"textDocument", {{"uri", session.document_uri(URI)}, {"version", 2}}},
                       {"contentChanges", lsp::json::array({{{"text", 5}}})},
                   });

    // The server keeps serving after each one
    const auto hover = session.request("textDocument/hover", session.at(URI, "x"));
    CHECK(hover["result"]["contents"]["value"].is_string());
}

TEST_CASE("ghoti lsp prepares a rename for every symbol it finds the uses of") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto local = session.request("textDocument/prepareRename", session.at(URI, "total_use"));
    REQUIRE(local.contains("result"));
    CHECK(local["result"]["placeholder"] == "total");
    CHECK(local["result"]["range"]["start"] == session.position("total_use"));

    const auto function = session.request("textDocument/prepareRename", session.at(URI, "add_use"));
    CHECK(function["result"]["placeholder"] == "add");

    // A type from its declaration or a use in type position, and a field
    const auto type = session.request("textDocument/prepareRename", session.at(URI, "box_decl"));
    CHECK(type["result"]["placeholder"] == "Box");
    const auto type_use = session.request("textDocument/prepareRename", session.at(URI, "box_use"));
    CHECK(type_use["result"]["placeholder"] == "Box");
    const auto field = session.request("textDocument/prepareRename", session.at(URI, "field_use"));
    CHECK(field["result"]["placeholder"] == "w");

    const auto keyword = session.request("textDocument/prepareRename", session.at(URI, "keyword"));
    CHECK(error_code(keyword) == lsp::error_code::REQUEST_FAILED);
}

TEST_CASE("ghoti lsp renames a function and its uses, refusing a name that isn't one") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto keyword =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "fn"}}));
    CHECK(error_code(keyword) == lsp::error_code::REQUEST_FAILED);
    const auto spaced =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "a b"}}));
    CHECK(error_code(spaced) == lsp::error_code::REQUEST_FAILED);
    // A type renames at its declaration, its use in type position and its initializer
    const auto type =
        session.request("textDocument/rename", session.at(URI, "box_decl", {{"newName", "Crate"}}));
    CHECK(type["result"]["changes"][URI].size() == 3);
    // A local can't take the name another one uses in its scope
    const auto taken =
        session.request("textDocument/rename", session.at(URI, "total_decl", {{"newName", "bx"}}));
    CHECK(error_code(taken) == lsp::error_code::REQUEST_FAILED);

    const auto renamed =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "sum"}}));
    const auto edits{renamed["result"]["changes"][URI]};
    REQUIRE(edits.size() == 2);
    std::vector<lsp::json> starts;
    for (const auto edit : edits) {
        CHECK(edit["newText"] == "sum");
        starts.emplace_back(edit["range"]["start"]);
    }
    CHECK(starts ==
          std::vector<lsp::json>{session.position("add_decl"), session.position("add_use")});
}

TEST_CASE("ghoti lsp renames with versioned document changes when the client takes them") {
    lsp_session session{
        {.capabilities = {{"workspace", {{"workspaceEdit", {{"documentChanges", true}}}}}}}};
    session.open(URI, RENAME_SOURCE);
    session.change(URI, RENAME_SOURCE);

    const auto renamed =
        session.request("textDocument/rename", session.at(URI, "total_decl", {{"newName", "sum"}}));
    const auto changes{renamed["result"]["documentChanges"]};
    REQUIRE(changes.size() == 1);
    CHECK(changes[0]["textDocument"]["uri"] == URI);
    CHECK(changes[0]["textDocument"]["version"] == 2);
    CHECK(changes[0]["edits"].size() == 2);
}

TEST_CASE("ghoti lsp refuses to rename a symbol declared in a file outside the workspace") {
    const tempdir dir{"session_rename_outside"};
    dir.write("helper.gh", "pub const value = 42;\n");
    const auto uri{path_utils::path_to_uri(dir.path / "main.gh")};

    lsp_session session;
    session.open(uri,
                 "import \"helper.gh\" as helper;\n"
                 "pub const x = helper.${value}value;\n");
    const auto refused =
        session.request("textDocument/rename", session.at(uri, "value", {{"newName", "amount"}}));
    CHECK(error_code(refused) == lsp::error_code::REQUEST_FAILED);
    CHECK(error_message(refused).find("outside the workspace") != std::string::npos);
}

TEST_CASE("ghoti lsp shows a definition in the builtin module in a real, read-only file") {
    const tempdir cache{"session_builtin_cache"};
    const auto    outer{std::string{get_env("GHOTI_CACHE_DIR").value_or("")}};
    set_env("GHOTI_CACHE_DIR", cache.path.string());
    const auto restore{gsl::finally([&] { set_env("GHOTI_CACHE_DIR", outer); })};

    lsp_session session;
    session.open(URI,
                 "import std;\n"
                 "pub const main = fn(): i32 {\n"
                 "    let o: std.Option(i32) = .some(1);\n"
                 "    return o.${unwrap_or}unwrap_or(0);\n"
                 "};\n");
    const auto found = session.request("textDocument/definition", session.at(URI, "unwrap_or"));
    const auto path{path_utils::uri_to_path(read<std::string>(found["result"]["uri"]))};
    REQUIRE(path);
    CHECK(path_utils::is_within(*path, cache.path));
    REQUIRE(path_utils::is_file(*path));
    CHECK((std::filesystem::status(*path).permissions() & std::filesystem::perms::owner_write) ==
          std::filesystem::perms::none);

    const auto text{path_utils::read_file(*path)};
    const auto line{read<usize>(found["result"]["range"]["start"]["line"])};
    usize      start{0};
    for (usize i{0}; i < line; ++i) { start = text.find('\n', start) + 1; }
    CHECK(stdx::string::substr(text, start, text.find('\n', start) - start).contains("unwrap_or"));
}

TEST_CASE("ghoti lsp lists a declaration once in its references") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto found =
        session.request("textDocument/references",
                        session.at(URI, "add_decl", {{"context", {{"includeDeclaration", true}}}}));
    const auto locations{found["result"]};
    REQUIRE(locations.size() == 2);
    CHECK(locations[0] != locations[1]);
}

TEST_CASE("ghoti lsp keeps reading edits while the client hasn't read what it published") {
    // Enough diagnostics that publishing them fills the pipe to a client busy writing
    tempdir     dir{"session_flood"};
    std::string broken;
    for (usize i{0}; i < 40; ++i) { broken += fmt::format("pub const x{}: i32 = true;\n", i); }
    for (usize file{0}; file < 60; ++file) { dir.write(fmt::format("f{}.gh", file), broken); }

    lsp_session session{{.workspace = dir.path}};
    const auto  uri{path_utils::path_to_uri(dir.path / "f0.gh")};
    std::string large{broken};
    while (large.size() < usize{64} * 1'024) {
        large += "// padding the edit out to a large message\n";
    }

    session.open(uri, "pub const ${x}x = 1;\n");
    for (usize i{0}; i < 16; ++i) { session.send_change(uri, large); }
    session.send_change(uri, "pub const ${x}x = 1;\n");
    CHECK(session.request("textDocument/hover", session.at(uri, "x")).contains("result"));
}

TEST_CASE("ghoti lsp publishes only diagnostics that changed, with the version they're for") {
    tempdir dir{"session_publish_diff"};
    dir.write("broken.gh", "pub const b: i32 = true;\n");
    lsp_session session{{.workspace = dir.path}};
    const auto  broken{path_utils::path_to_uri(dir.path / "broken.gh")};
    const auto  edited{path_utils::path_to_uri(dir.path / "edited.gh")};

    session.open(edited, "pub const e = 1;\n");
    CHECK(session.published_version(edited) == i64{1});
    // A closed file's come once the rest of the workspace is analyzed, after the open document's
    session.await_diagnostics(broken);
    CHECK(session.diagnostics(broken).size() == 1);
    const auto broken_publications{session.publications(broken)};
    const auto edited_publications{session.publications(edited)};

    // An edit that changes nothing analyzed still tells the client its version is clean
    session.change(edited, "pub const e = 1; // a comment\n");
    session.change(edited, "pub const e: i32 = true;\n");
    CHECK(session.publications(edited) == edited_publications + 2);
    CHECK(session.published_version(edited) == i64{3});
    CHECK(session.diagnostics(edited).size() == 1);
    CHECK(session.publications(broken) == broken_publications);
    CHECK_FALSE(session.published_version(broken));
}

TEST_CASE("ghoti lsp formats a range, and the declaration a typed } closes") {
    lsp_session                session;
    constexpr std::string_view text{"const a=1;\nconst f=fn():i32{\nreturn 1;\n};\n"};
    session.open(URI, text);
    const lsp::json options{{"tabSize", 4}, {"insertSpaces", true}};

    const auto ranged = session.request(
        "textDocument/rangeFormatting",
        {{"textDocument", {{"uri", URI}}},
         {"range",
          {{"start", {{"line", 0}, {"character", 0}}}, {"end", {{"line", 1}, {"character", 0}}}}},
         {"options", options}});
    REQUIRE(ranged["result"].size() == 1);
    CHECK(read<std::string>(ranged["result"][0]["newText"]) == "const a = 1;\n");

    const auto typed = session.request("textDocument/onTypeFormatting",
                                       {{"textDocument", {{"uri", URI}}},
                                        {"position", {{"line", 3}, {"character", 1}}},
                                        {"ch", "}"},
                                        {"options", options}});
    REQUIRE(typed["result"].size() == 1);
    CHECK(read<std::string>(typed["result"][0]["newText"]) ==
          "const f = fn(): i32 {\n    return 1;\n");
}

TEST_CASE("ghoti lsp formats with a tab size kept between 1 and 16") {
    lsp_session                session;
    constexpr std::string_view unformatted{"pub const f = fn(): i32 {\nreturn 1;\n};\n"};
    session.open(URI, unformatted);

    // The document as the client has it after applying the edit, which spans only what changed
    const auto format_with = [&](i64 tab_size) {
        const auto response =
            session.request("textDocument/formatting",
                            {{"textDocument", {{"uri", URI}}},
                             {"options", {{"tabSize", tab_size}, {"insertSpaces", true}}}});
        REQUIRE(response["result"].size() == 1);
        const auto& edit{response["result"][0]};
        const auto  change = lsp::json::array(
            {{{"range", edit["range"]}, {"text", read<std::string>(edit["newText"])}}});
        return lsp::apply_content_changes(std::string{unformatted}, change).value();
    };
    CHECK(format_with(0) == "pub const f = fn(): i32 {\n return 1;\n};\n");
    CHECK(format_with(-4) == "pub const f = fn(): i32 {\n return 1;\n};\n");
    CHECK(format_with(70'000) ==
          "pub const f = fn(): i32 {\n" + std::string(16, ' ') + "return 1;\n};\n");
}

} // namespace ghoti::tests

namespace ghoti::tests {

namespace {

// Thousands of functions written with no indentation, which formatting has to indent
[[nodiscard]] auto unindented_functions(usize count) -> std::string {
    std::string text;
    for (usize i{0}; i < count; ++i) {
        text += fmt::format("pub const step{} = fn(): i32 {{\nlet x = {};\nreturn x;\n}};\n", i, i);
    }
    return text;
}

constexpr usize LARGE_FILE_FUNCTIONS{4'000};

} // namespace

TEST_CASE("ghoti lsp answers a hover while a large file is still formatting") {
    lsp_session session;
    const auto  large{lsp_session::document_uri("session_large.gh")};
    session.open(large, unindented_functions(LARGE_FILE_FUNCTIONS));
    session.open(URI, "pub const ${x}x = 5;\n");

    const auto formatting{
        session.send_request("textDocument/formatting",
                             {{"textDocument", {{"uri", large}}},
                              {"options", {{"tabSize", 4}, {"insertSpaces", true}}}})};
    const auto hover = session.request("textDocument/hover", session.at(URI, "x"));
    CHECK(hover["result"]["contents"]["value"].is_string());
    CHECK_FALSE(session.has_response(formatting));

    const auto formatted = session.await_response(formatting);
    REQUIRE(formatted["result"].size() == 1);
    CHECK(read<std::string>(formatted["result"][0]["newText"]).contains("\n    return x;\n"));
}

TEST_CASE("ghoti lsp answers formatting cancelled while it runs once, as cancelled") {
    lsp_session session;
    const auto  large{lsp_session::document_uri("session_large.gh")};
    session.open(large, unindented_functions(LARGE_FILE_FUNCTIONS));

    const auto formatting{
        session.send_request("textDocument/formatting",
                             {{"textDocument", {{"uri", large}}},
                              {"options", {{"tabSize", 4}, {"insertSpaces", true}}}})};
    session.notify("$/cancelRequest", {{"id", formatting}});
    const auto cancelled = session.await_response(formatting);
    CHECK(cancelled["error"]["code"] == lsp::error_code::REQUEST_CANCELLED);

    // The result it finished with later isn't sent: a second response would fail the test here
    const auto symbols =
        session.request("textDocument/documentSymbol", {{"textDocument", {{"uri", large}}}});
    CHECK(symbols["result"].size() == LARGE_FILE_FUNCTIONS);
    CHECK(session.shut_down() == 0);
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("ghoti lsp answers a query away from an edit from the analysis before it") {
    // Long enough that only a query waiting on it starts the next analysis early
    lsp_session session{{.debounce_ms = "60000"}};
    const auto  uri{lsp_session::document_uri("session_stale.gh")};
    // The open is debounced too, so a query is what starts the first analysis
    session.send_open(uri,
                      "pub const b = ${use}a;\n"
                      "// a note\n"
                      "pub const ${decl}a: i32 = 1;\n");
    DISCARD(session.request("textDocument/hover", session.at(uri, "use")));

    // A line added between the use and the declaration moves the declaration down one
    session.send_change(uri,
                        "pub const b = ${use}a;\n"
                        "// a note\n"
                        "// and another\n"
                        "pub const ${decl}a: i32 = 1;\n");
    const auto hover = session.request("textDocument/hover", session.at(uri, "use"));
    CHECK(hover["result"]["contents"]["value"].is_string());
    const auto definition = session.request("textDocument/definition", session.at(uri, "use"));
    CHECK(definition["result"]["range"]["start"] == session.position("decl"));
    CHECK(session.published_version(uri) == i64{1});

    // On the edited line the query waits for an analysis of the text it asks about
    session.send_change(uri,
                        "pub const b = ${use}a;\n"
                        "// a note, ${note}edited\n"
                        "// and another\n"
                        "pub const ${decl}a: i32 = 1;\n");
    DISCARD(session.request("textDocument/hover", session.at(uri, "note")));
    CHECK(session.published_version(uri) == i64{3});
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("ghoti lsp publishes an open document's diagnostics before the workspace's") {
    tempdir dir{"session_open_first"};
    dir.write("opened.gh", "pub const value: i32 = 1;\n");
    dir.write("closed.gh",
              "import \"opened.gh\" as opened;\n"
              "pub const c: i32 = opened.value;\n"
              "pub const bad: i32 = true;\n");
    lsp_session session{{.workspace = dir.path}};
    const auto  opened{path_utils::path_to_uri(dir.path / "opened.gh")};
    const auto  closed{
        path_utils::path_to_uri(std::filesystem::weakly_canonical(dir.path / "closed.gh"))};

    session.open(opened, "pub const ${value}value: i32 = 1;\n");
    CHECK(session.publications(closed) == 0);

    // Only an analysis of the closed file too finds its use, so references wait for one
    const auto references = session.request(
        "textDocument/references",
        session.at(opened, "value", {{"context", {{"includeDeclaration", false}}}}));
    REQUIRE(references["result"].size() == 1);
    CHECK(references["result"][0]["uri"] == closed);
    session.await_diagnostics(closed);
    CHECK(session.diagnostics(closed).size() == 1);
}

TEST_CASE("ghoti lsp shows progress while it analyzes the workspace after the open documents") {
    tempdir         dir{"session_progress"};
    constexpr usize CLOSED_FILES{6};
    for (usize i{0}; i < CLOSED_FILES; ++i) {
        dir.write(fmt::format("closed{}.gh", i),
                  "import std;\n"
                  "pub const same = std.mem.eql(\"a\", \"b\");\n"
                  "pub const bad: i32 = true;\n");
    }
    lsp_session session{
        {.capabilities = {{"window", {{"workDoneProgress", true}}}}, .workspace = dir.path}};
    session.open(path_utils::path_to_uri(dir.path / "opened.gh"), "pub const ${o}o = 1;\n");
    for (usize i{0}; i < CLOSED_FILES; ++i) {
        session.await_diagnostics(
            path_utils::path_to_uri(dir.path / fmt::format("closed{}.gh", i)));
    }

    // The end follows the last diagnostics, so a request after them reads it
    DISCARD(session.request("workspace/symbol", {{"query", "same"}}));
    CHECK(session.progress() == std::vector<std::string>{"begin", "end"});
}

TEST_CASE(
    "ghoti lsp resolves a completion item, and writes calls as snippets for a client that asks") {
    const auto  uri{lsp_session::document_uri("session_completion.gh")};
    lsp_session session{
        {.capabilities = {{"textDocument",
                           {{"completion", {{"completionItem", {{"snippetSupport", true}}}}}}}}}};
    session.open(uri,
                 "/// Adds two numbers\n"
                 "const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                 "pub const main = fn(): i32 {\n"
                 "    return ${here}1;\n"
                 "};\n");

    const auto listed = session.request("textDocument/completion", session.at(uri, "here"));
    stdx::option<lsp::json> add;
    for (const auto& item : listed["result"]["items"]) {
        if (item.value("label", "") == "add") { add.emplace(item); }
    }
    REQUIRE(add);
    CHECK(add->value("insertText", "") == "add($0)");
    CHECK_FALSE(add->contains("documentation"));

    const auto resolved = session.request("completionItem/resolve", *add);
    const auto result{resolved.member("result")};
    CHECK(result.member("documentation").value("value", "") == "Adds two numbers");
    CHECK(result.value("insertText", "") == "add($0)");
}

TEST_CASE(
    "ghoti lsp completes an import's path, and a name another file declares with its import") {
    tempdir dir{"session_imports"};
    dir.write("util.gh", "pub const helper_value = 3;\nconst helper_hidden = 4;\n");
    std::filesystem::create_directories(dir.path / "shapes");
    dir.write("shapes/box.gh", "pub const Box = struct { w: i32 };\n");
    lsp_session session{{.workspace = dir.path}};
    const auto  labels_at{[&](std::string_view uri, std::string_view marker) {
        const auto listed = session.request("textDocument/completion", session.at(uri, marker));
        std::vector<std::string> labels;
        for (const auto& item : listed["result"]["items"]) {
            labels.emplace_back(item.value("label", ""));
        }
        std::ranges::sort(labels);
        return labels;
    }};

    // The folder the file is in, then a folder inside it
    const auto importer{path_utils::path_to_uri(dir.path / "importer.gh")};
    session.open(importer, "import \"${top}\" as a;\nimport \"shapes/${inner}\" as b;\n");
    CHECK(labels_at(importer, "top") == std::vector<std::string>{"shapes/", "util.gh"});
    CHECK(labels_at(importer, "inner") == std::vector<std::string>{"box.gh"});

    // A file the workspace holds and this one doesn't import yet
    const auto user{path_utils::path_to_uri(dir.path / "user.gh")};
    session.open(user, "pub const main = fn(): i32 {\n    return helper${name};\n};\n");
    // A workspace symbol waits for every file to be analyzed, the ones not open included
    DISCARD(session.request("workspace/symbol", {{"query", "helper"}}));
    const auto listed = session.request("textDocument/completion", session.at(user, "name"));
    CHECK(listed["result"].value("isIncomplete", false));
    stdx::option<lsp::json> helper;
    for (const auto& item : listed["result"]["items"]) {
        CHECK(item.value("label", "") != "helper_hidden");
        if (item.value("label", "") == "helper_value") { helper.emplace(item); }
    }
    REQUIRE(helper);
    CHECK(helper->value("insertText", "") == "util.helper_value");
    const auto edits{helper->member("additionalTextEdits")};
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].value("newText", "") == "import \"util.gh\" as util;\n");
    CHECK(edits[0]["range"]["start"].value("line", 9) == 0);
}

TEST_CASE("ghoti lsp offers to use a name another file declares, with the import it needs") {
    tempdir dir{"session_import_fix"};
    dir.write("util.gh", "pub const helper_value = 3;\n");
    lsp_session            session{{.workspace = dir.path}};
    const auto             uri{path_utils::path_to_uri(dir.path / "user.gh")};
    const std::string_view text{"pub const main = fn(): i32 {\n    return helper_value;\n};\n"};
    session.open(uri, text);
    // A workspace symbol waits for every file to be analyzed, the ones not open included
    DISCARD(session.request("workspace/symbol", {{"query", "helper"}}));

    const auto diagnostics = session.diagnostics(uri);
    REQUIRE(diagnostics.size() == 1);
    const auto listed =
        session.request("textDocument/codeAction",
                        {{"textDocument", {{"uri", uri}}},
                         {"range", lsp::json{diagnostics[0]["range"]}},
                         {"context", {{"diagnostics", lsp::json{diagnostics.view()}}}}});
    INFO(listed.dump());
    stdx::option<lsp::json> use;
    for (const auto& action : listed["result"]) {
        if (action.value("title", "") == "Use 'util.helper_value'") { use.emplace(action); }
    }
    REQUIRE(use);
    const auto edits{use->member("edit").member("changes").member(uri)};
    REQUIRE(edits.size() == 2);
    CHECK(edits[0].value("newText", "") == "util.helper_value");
    CHECK(edits[1].value("newText", "") == "import \"util.gh\" as util;\n");
}

TEST_CASE("ghoti lsp goes from an interface and its member to what implements them, and back") {
    const auto  uri{lsp_session::document_uri("session_implementation.gh")};
    lsp_session session;
    session.open(uri,
                 "const Shape = interface {\n"
                 "    pub const ${required}area = fn(&self): i32;\n"
                 "};\n"
                 "const Box = struct { w: i32 };\n"
                 "const Dot = struct {};\n"
                 "impl ${named}Shape for ${box}Box {\n"
                 "    pub const ${box_area}area = fn(&self): i32 { return self.w; };\n"
                 "}\n"
                 "impl Shape for ${dot}Dot {\n"
                 "    pub const ${dot_area}area = fn(&self): i32 { return 0; };\n"
                 "}\n"
                 "pub const main = fn(): i32 {\n"
                 "    let b = Box{ .w = 1 };\n"
                 "    return ${local}b.area();\n"
                 "};\n");
    const auto starts_of{[&](std::string_view marker) {
        const auto found = session.request("textDocument/implementation", session.at(uri, marker));
        std::vector<std::string> starts;
        for (const auto& location : found["result"]) {
            starts.emplace_back(location["range"]["start"].dump());
        }
        return starts;
    }};
    const auto at{[&](std::string_view marker) { return session.position(marker).dump(); }};

    // The interface, from a use of its name, is implemented for each block's type
    CHECK(starts_of("named") == std::vector{at("box"), at("dot")});
    // Its member is implemented by each block's member of that name
    CHECK(starts_of("required") == std::vector{at("box_area"), at("dot_area")});
    // A block's member implements the interface's
    CHECK(starts_of("box_area") == std::vector{at("required")});
    // A local implements nothing
    CHECK(starts_of("local").empty());
}

TEST_CASE("ghoti lsp keeps going after an interface is written where code runs") {
    const std::string_view text{"pub const main = fn(): i32 {\n"
                                "    interface { const Unit: type; }\n"
                                "    return 0;\n"
                                "};\n"
                                "const ${x}x = 1;\n"};
    lsp_session            session;
    session.open(URI, text);
    session.change(URI, text);
    const auto hover = session.request("textDocument/hover", session.at(URI, "x"));
    CHECK(hover["result"].dump().contains("x"));
}

} // namespace ghoti::tests
