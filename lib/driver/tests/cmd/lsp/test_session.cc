#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <gsl/util>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/server.hh"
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

[[nodiscard]] auto error_code(lsp::json_view response) -> i64 {
    return response.member("error").value("code", i64{0});
}

[[nodiscard]] auto error_message(lsp::json_view response) -> std::string {
    return response.member("error").value("message", "");
}

} // namespace

TEST_CASE("ghoti lsp refuses requests before initialize and after shutdown") {
    lsp_session session{{.initialize = false}};
    const auto  early = session.request("workspace/symbol", {{"query", ""}});
    CHECK(error_code(early) == cmd::SERVER_NOT_INITIALIZED);

    // A notification before `initialize` is dropped, not answered
    session.notify(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", URI}, {"languageId", "ghoti"}, {"version", 1}, {"text", ""}}}});
    const auto init = session.request("initialize", {{"capabilities", lsp::json::object()}});
    CHECK(init.contains("result"));

    const auto shutdown = session.request("shutdown");
    CHECK(shutdown.at("result").is_null());
    const auto late = session.request("workspace/symbol", {{"query", ""}});
    CHECK(error_code(late) == cmd::INVALID_REQUEST);
    CHECK(session.shut_down() == 0);
}

TEST_CASE("ghoti lsp answers malformed parameters with InvalidParams") {
    lsp_session session;
    session.open(URI, "pub const ${x}x = 5;\n");

    CHECK(error_code(session.request(
              "textDocument/hover", {{"position", session.position("x")}})) == cmd::INVALID_PARAMS);
    CHECK(error_code(session.request(
              "textDocument/hover",
              {{"textDocument", {{"uri", 5}}}, {"position", session.position("x")}})) ==
          cmd::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/hover",
                                     {{"textDocument", {{"uri", URI}}},
                                      {"position", {{"line", 0.5}, {"character", 10}}}})) ==
          cmd::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/hover",
                                     {{"textDocument", {{"uri", URI}}},
                                      {"position", {{"line", -1}, {"character", 10}}}})) ==
          cmd::INVALID_PARAMS);
    CHECK(error_code(session.request("workspace/symbol", {{"query", 5}})) == cmd::INVALID_PARAMS);
    CHECK(error_code(session.request("textDocument/rename", session.at(URI, "x"))) ==
          cmd::INVALID_PARAMS);

    // The server keeps serving after each one
    CHECK(session.request("textDocument/hover", session.at(URI, "x")).contains("result"));
}

TEST_CASE("ghoti lsp prepares a rename only for symbols whose uses it finds") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto local = session.request("textDocument/prepareRename", session.at(URI, "total_use"));
    REQUIRE(local.contains("result"));
    CHECK(local.at("result").at("placeholder") == "total");
    CHECK(local.at("result").at("range").at("start") == session.position("total_use"));

    const auto function = session.request("textDocument/prepareRename", session.at(URI, "add_use"));
    CHECK(function.at("result").at("placeholder") == "add");

    const auto type = session.request("textDocument/prepareRename", session.at(URI, "box_decl"));
    CHECK(error_code(type) == cmd::REQUEST_FAILED);
    CHECK(error_message(type).find("a type") != std::string::npos);
    // A use in type position isn't indexed yet, so there's nothing to rename from there either
    const auto type_use = session.request("textDocument/prepareRename", session.at(URI, "box_use"));
    CHECK(error_code(type_use) == cmd::REQUEST_FAILED);

    const auto field = session.request("textDocument/prepareRename", session.at(URI, "field_use"));
    CHECK(error_code(field) == cmd::REQUEST_FAILED);
    CHECK(error_message(field).find("a field") != std::string::npos);

    const auto keyword = session.request("textDocument/prepareRename", session.at(URI, "keyword"));
    CHECK(error_code(keyword) == cmd::REQUEST_FAILED);
}

TEST_CASE("ghoti lsp renames a function and its uses, refusing a name that isn't one") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto keyword =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "fn"}}));
    CHECK(error_code(keyword) == cmd::REQUEST_FAILED);
    const auto spaced =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "a b"}}));
    CHECK(error_code(spaced) == cmd::REQUEST_FAILED);
    const auto type =
        session.request("textDocument/rename", session.at(URI, "box_decl", {{"newName", "Crate"}}));
    CHECK(error_code(type) == cmd::REQUEST_FAILED);

    const auto renamed =
        session.request("textDocument/rename", session.at(URI, "add_use", {{"newName", "sum"}}));
    const auto edits{renamed.at("result").at("changes").at(URI)};
    REQUIRE(edits.size() == 2);
    std::vector<lsp::json> starts;
    for (const auto edit : edits) {
        CHECK(edit.at("newText") == "sum");
        starts.emplace_back(edit.at("range").at("start"));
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
    const auto changes{renamed.at("result").at("documentChanges")};
    REQUIRE(changes.size() == 1);
    CHECK(changes.at(0).at("textDocument").at("uri") == URI);
    CHECK(changes.at(0).at("textDocument").at("version") == 2);
    CHECK(changes.at(0).at("edits").size() == 2);
}

TEST_CASE("ghoti lsp refuses to rename a symbol declared in a file outside the workspace") {
    tempdir dir{"session_rename_outside"};
    dir.write("helper.gh", "pub const value = 42;\n");
    const auto uri{path_utils::path_to_uri(dir.path / "main.gh")};

    lsp_session session;
    session.open(uri,
                 "import \"helper.gh\" as helper;\n"
                 "pub const x = helper.${value}value;\n");
    const auto refused =
        session.request("textDocument/rename", session.at(uri, "value", {{"newName", "amount"}}));
    CHECK(error_code(refused) == cmd::REQUEST_FAILED);
    CHECK(error_message(refused).find("outside the workspace") != std::string::npos);
}

TEST_CASE("ghoti lsp shows a definition in the builtin module in a real, read-only file") {
    tempdir    cache{"session_builtin_cache"};
    const auto outer{std::string{get_env("GHOTI_CACHE_DIR").value_or("")}};
    set_env("GHOTI_CACHE_DIR", cache.path.string());
    const auto restore{gsl::finally([&] { set_env("GHOTI_CACHE_DIR", outer); })};

    lsp_session session;
    session.open(URI,
                 "import std;\n"
                 "pub const main = fn(): i32 {\n"
                 "    let o: std.Option(i32) = .${of}of(1);\n"
                 "    return 0;\n"
                 "};\n");
    const auto found = session.request("textDocument/definition", session.at(URI, "of"));
    const auto path{path_utils::uri_to_path(found.at("result").at("uri").get<std::string>())};
    REQUIRE(path);
    CHECK(path_utils::is_within(*path, cache.path));
    REQUIRE(path_utils::is_file(*path));
    CHECK((std::filesystem::status(*path).permissions() & std::filesystem::perms::owner_write) ==
          std::filesystem::perms::none);

    const auto text{path_utils::read_file(*path)};
    const auto line{found.at("result").at("range").at("start").at("line").get<usize>()};
    usize      start{0};
    for (usize i{0}; i < line; ++i) { start = text.find('\n', start) + 1; }
    CHECK(text.substr(start, text.find('\n', start) - start).find("of") != std::string::npos);
}

TEST_CASE("ghoti lsp lists a declaration once in its references") {
    lsp_session session;
    session.open(URI, RENAME_SOURCE);

    const auto found =
        session.request("textDocument/references",
                        session.at(URI, "add_decl", {{"context", {{"includeDeclaration", true}}}}));
    const auto locations{found.at("result")};
    REQUIRE(locations.size() == 2);
    CHECK(locations.at(0) != locations.at(1));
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
    while (large.size() < 64 * 1'024) { large += "// padding the edit out to a large message\n"; }

    // Before the fix the server's reader thread waited to flush its output before reading these,
    // while this thread waited to finish writing them before reading anything
    session.open(uri, "pub const ${x}x = 1;\n");
    for (usize i{0}; i < 16; ++i) { session.send_change(uri, large); }
    session.send_change(uri, "pub const ${x}x = 1;\n");
    CHECK(session.request("textDocument/hover", session.at(uri, "x")).contains("result"));
}

TEST_CASE("ghoti lsp formats with a tab size kept between 1 and 16") {
    lsp_session session;
    session.open(URI, "pub const f = fn(): i32 {\nreturn 1;\n};\n");

    const auto format_with = [&](i64 tab_size) {
        const auto response =
            session.request("textDocument/formatting",
                            {{"textDocument", {{"uri", URI}}},
                             {"options", {{"tabSize", tab_size}, {"insertSpaces", true}}}});
        return response.at("result").at(0).at("newText").get<std::string>();
    };
    CHECK(format_with(0) == "pub const f = fn(): i32 {\n return 1;\n};\n");
    CHECK(format_with(-4) == "pub const f = fn(): i32 {\n return 1;\n};\n");
    CHECK(format_with(70'000) ==
          "pub const f = fn(): i32 {\n" + std::string(16, ' ') + "return 1;\n};\n");
}

} // namespace ghoti::tests
