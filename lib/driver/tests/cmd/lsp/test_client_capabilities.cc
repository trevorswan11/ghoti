#include <string>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"

namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("client_capabilities.gh")};

constexpr std::string_view SOURCE{
    "const Box = struct {\n"
    "    w: i32,\n"
    "    /// Makes one\n"
    "    pub const make = fn(width: i32): Box { return .{ .w = width }; };\n"
    "};\n"
    "pub const main = fn(): i32 {\n"
    "    const b = Box.make(${arg}1);\n"
    "    return b.w;\n"
    "};\n"};

} // namespace

TEST_CASE("ghoti lsp sends an outline as a tree only to a client that takes one") {
    lsp_session flat;
    flat.open(URI, SOURCE);
    const auto listed =
        flat.request("textDocument/documentSymbol", {{"textDocument", {{"uri", URI}}}});
    const auto symbols{listed["result"]};
    REQUIRE(symbols.size() >= 3);
    CHECK(symbols[0]["location"]["uri"] == URI);
    CHECK_FALSE(symbols[0].contains("children"));
    CHECK(symbols[1]["containerName"] == "Box");

    lsp_session tree{
        {.capabilities = {{"textDocument",
                           {{"documentSymbol", {{"hierarchicalDocumentSymbolSupport", true}}}}}}}};
    tree.open(URI, SOURCE);
    const auto nested =
        tree.request("textDocument/documentSymbol", {{"textDocument", {{"uri", URI}}}});
    CHECK(nested["result"][0]["children"].size() == 2);
}

TEST_CASE("ghoti lsp writes signature parameters and docs the way the client takes them") {
    lsp_session plain{
        {.capabilities = {{"textDocument",
                           {{"signatureHelp",
                             {{"signatureInformation",
                               {{"documentationFormat", lsp::json::array({"plaintext"})}}}}}}}}}};
    plain.open(URI, SOURCE);
    const auto help = plain.request("textDocument/signatureHelp", plain.at(URI, "arg"));
    const auto sig{help["result"]["signatures"][0]};
    CHECK(sig["parameters"][0]["label"] == "width: i32");
    CHECK(sig["documentation"]["kind"] == "plaintext");

    lsp_session offsets{
        {.capabilities = {{"textDocument",
                           {{"signatureHelp",
                             {{"signatureInformation",
                               {{"parameterInformation", {{"labelOffsetSupport", true}}}}}}}}}}}};
    offsets.open(URI, SOURCE);
    const auto ranged = offsets.request("textDocument/signatureHelp", offsets.at(URI, "arg"));
    const auto ranged_sig{ranged["result"]["signatures"][0]};
    CHECK(ranged_sig["parameters"][0]["label"].is_array());
    CHECK(ranged_sig["documentation"]["kind"] == "markdown");
}

TEST_CASE("ghoti lsp versions a code action's edit when the client takes versioned edits") {
    lsp_session session{
        {.capabilities = {{"workspace", {{"workspaceEdit", {{"documentChanges", true}}}}}}}};
    session.open(URI, "pub const f = fn(): i32 {\n    let x = 1;\n    return 0;\n};\n");
    const auto diagnostics = session.diagnostics(URI);
    REQUIRE(diagnostics.size() == 1);
    const auto actions = session.request("textDocument/codeAction",
                                         {{"textDocument", {{"uri", URI}}},
                                          {"range", diagnostics[0]["range"]},
                                          {"context", {{"diagnostics", diagnostics}}}});
    REQUIRE(actions["result"].size() >= 1);
    const auto edit{actions["result"][0]["edit"]};
    REQUIRE(edit.contains("documentChanges"));
    CHECK(edit["documentChanges"][0]["textDocument"]["uri"] == URI);
    CHECK(edit["documentChanges"][0]["textDocument"]["version"] == 1);
    CHECK_FALSE(edit.contains("changes"));
}

} // namespace ghoti::tests
