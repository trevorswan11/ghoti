#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/semantic_tokens.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"

namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("semantic_tokens.gh")};

constexpr std::string_view SOURCE{
    "pub const ${color}Color = enum { ${red}red, green };\n"
    "pub const ${point}Point = struct { ${x}x: i32 };\n"
    "const ${shape}Shape = interface { pub const area = fn(&self): i32; };\n"
    "pub const ${scale}scale = fn(comptime ${t}T: type, ${value}value: T, comptime ${n}n: i32): T "
    "{\n"
    "    return value * n;\n"
    "};\n"
    "pub const main = fn(): i32 {\n"
    "    let mut ${total}total = ${call}scale(i32, 2, 3);\n"
    "    const ${p}p = ${point_use}Point{ .x = 1 };\n"
    "    total += p.${x_use}x;\n"
    "    _ = ${color_use}Color.red;\n"
    "    return total;\n"
    "};\n"};

// A decoded token: where it starts, its type's and modifiers' names
struct token {
    usize                    line;
    usize                    character;
    std::string              type;
    std::vector<std::string> modifiers;
};

[[nodiscard]] auto decode(lsp::json_view data) -> std::vector<token> {
    const auto         legend = lsp::semantic_tokens_legend();
    std::vector<token> out;
    usize              line{0};
    usize              character{0};
    for (usize i{0}; i + 4 < data.size(); i += 5) {
        const auto delta_line{read<usize>(data[i])};
        line += delta_line;
        character =
            delta_line == 0 ? character + read<usize>(data[i + 1]) : read<usize>(data[i + 1]);
        token      found{.line      = line,
                         .character = character,
                         .type = read<std::string>(legend["tokenTypes"][read<usize>(data[i + 3])]),
                         .modifiers = {}};
        const auto bits{read<usize>(data[i + 4])};
        for (usize bit{0}; bit < legend["tokenModifiers"].size(); ++bit) {
            if ((bits >> bit) & 1U) {
                found.modifiers.emplace_back(read<std::string>(legend["tokenModifiers"][bit]));
            }
        }
        out.emplace_back(std::move(found));
    }
    return out;
}

// The token at the marker `name`, as `type mod mod`
[[nodiscard]] auto at(const lsp_session&        session,
                      const std::vector<token>& tokens,
                      std::string_view          name) -> std::string {
    const auto position = session.position(name);
    for (const auto& found : tokens) {
        if (found.line != read<usize>(position["line"]) ||
            found.character != read<usize>(position["character"])) {
            continue;
        }
        auto text{found.type};
        for (const auto& modifier : found.modifiers) { text += " " + modifier; }
        return text;
    }
    return "none";
}

} // namespace

TEST_CASE("ghoti lsp colors names by what they declare") {
    lsp_session session;
    session.open(URI, SOURCE);
    const auto response =
        session.request("textDocument/semanticTokens/full", {{"textDocument", {{"uri", URI}}}});
    REQUIRE(response["result"]["resultId"].is_string());
    const auto tokens{decode(response["result"]["data"])};

    CHECK(at(session, tokens, "color") == "enum declaration");
    CHECK(at(session, tokens, "red") == "enumMember declaration");
    CHECK(at(session, tokens, "point") == "struct declaration");
    CHECK(at(session, tokens, "x") == "property declaration");
    CHECK(at(session, tokens, "shape") == "interface declaration");
    CHECK(at(session, tokens, "scale") == "function declaration");
    CHECK(at(session, tokens, "t") == "typeParameter declaration comptime");
    CHECK(at(session, tokens, "value") == "parameter declaration");
    CHECK(at(session, tokens, "n") == "parameter declaration comptime");
    CHECK(at(session, tokens, "total") == "variable declaration mutable");
    CHECK(at(session, tokens, "call") == "function");
    CHECK(at(session, tokens, "p") == "variable declaration readonly");
    CHECK(at(session, tokens, "point_use") == "struct");
    CHECK(at(session, tokens, "x_use") == "property");
    CHECK(at(session, tokens, "color_use") == "enum");
}

TEST_CASE("ghoti lsp answers semantic tokens for a range and as a delta") {
    lsp_session session;
    session.open(URI, SOURCE);
    const auto whole =
        session.request("textDocument/semanticTokens/full", {{"textDocument", {{"uri", URI}}}});
    const auto id{read<std::string>(whole["result"]["resultId"])};

    const auto ranged = session.request("textDocument/semanticTokens/range",
                                        {{"textDocument", {{"uri", URI}}},
                                         {"range",
                                          {{"start", {{"line", 0}, {"character", 0}}},
                                           {"end", {{"line", 0}, {"character", 100}}}}}});
    CHECK(decode(ranged["result"]["data"]).size() == 3);

    // The same text again is an empty delta, an edit a delta from the result before
    const auto same = session.request("textDocument/semanticTokens/full/delta",
                                      {{"textDocument", {{"uri", URI}}}, {"previousResultId", id}});
    CHECK(same["result"]["edits"].empty());
    const auto next_id{read<std::string>(same["result"]["resultId"])};
    CHECK(next_id != id);

    std::string edited{SOURCE};
    edited.replace(edited.find("let mut ${total}total"), 8, "const ");
    session.change(URI, edited);
    const auto changed =
        session.request("textDocument/semanticTokens/full/delta",
                        {{"textDocument", {{"uri", URI}}}, {"previousResultId", next_id}});
    REQUIRE(changed["result"]["edits"].size() == 1);

    // A result the server doesn't hold gets the whole of the tokens
    const auto stale =
        session.request("textDocument/semanticTokens/full/delta",
                        {{"textDocument", {{"uri", URI}}}, {"previousResultId", "nope"}});
    CHECK(stale["result"]["data"].is_array());
}

TEST_CASE("Semantic token edits replace only what changed between the two results") {
    const std::vector<u32> before{1, 2, 3, 4, 5, 6};
    const std::vector<u32> after{1, 2, 9, 5, 6};
    const auto             edits = lsp::semantic_token_edits(before, after);
    REQUIRE(edits.size() == 1);
    CHECK(edits[0]["start"] == 2);
    CHECK(edits[0]["deleteCount"] == 2);
    CHECK(edits[0]["data"].size() == 1);
    CHECK(lsp::semantic_token_edits(before, before).empty());
}

} // namespace ghoti::tests
