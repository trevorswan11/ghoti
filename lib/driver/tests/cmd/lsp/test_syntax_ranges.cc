#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/syntax_ranges.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

struct folded {
    usize       start;
    usize       end;
    std::string kind;

    auto operator==(const folded&) const -> bool = default;
};

[[nodiscard]] auto folds_of(std::string_view text) -> std::vector<folded> {
    const auto          ranges = lsp::folding_ranges(text);
    std::vector<folded> out;
    for (usize i{0}; i < ranges.size(); ++i) {
        const auto range{ranges[i]};
        out.push_back({.start = read<usize>(range["startLine"]),
                       .end   = read<usize>(range["endLine"]),
                       .kind  = range.contains("kind") ? read<std::string>(range["kind"]) : ""});
    }
    return out;
}

// The ranges of a selection from the innermost out, as `line:col-line:col`
[[nodiscard]] auto chain_of(lsp::json_view selection) -> std::vector<std::string> {
    std::vector<std::string> out;
    for (auto at{selection}; !at.is_null(); at = at["parent"]) {
        const auto range{at["range"]};
        out.push_back(std::to_string(read<usize>(range["start"]["line"])) + ":" +
                      std::to_string(read<usize>(range["start"]["character"])) + "-" +
                      std::to_string(read<usize>(range["end"]["line"])) + ":" +
                      std::to_string(read<usize>(range["end"]["character"])));
        if (!at.contains("parent")) { break; }
    }
    return out;
}

} // namespace

TEST_CASE("Folding ranges cover blocks, calls, comment runs and import runs") {
    CHECK(folds_of(R"(// one
// two
import std;
import "a.gh" as a;
pub import "b.gh" as b;

const f = fn(x: i32): i32 {
    const y = g(
        1,
        2,
    );
    return y; };
)") == std::vector<folded>{
           {0, 1, "comment"},
           {2, 4, "imports"},
           {6, 10, {}},
           {7, 9, {}},
       });
}

TEST_CASE("Folding keeps one range per line and leaves single-line pairs and stray closers") {
    CHECK(folds_of(R"(const x = call(.{
    .a = 1,
});
const y = (1);
}
const z = [_]i32{
    1,
)") == std::vector<folded>{{0, 1, {}}});
}

TEST_CASE("Folding ranges come from tokens, so a file that doesn't parse still folds") {
    CHECK(folds_of(R"(const f = fn(): void {
    let = ;
    if (
}
)") == std::vector<folded>{{0, 2, {}}});
}

TEST_CASE("Folding a multiline string folds its lines") {
    CHECK(folds_of("const s =\n    \\\\one\n    \\\\two\n;\n") == std::vector<folded>{{1, 2, {}}});
}

TEST_CASE("A selection range grows from the name at the cursor out to the whole file") {
    constexpr std::string_view         text{"const f = fn(a: i32): i32 {\n    return a + 1;\n};\n"};
    const std::vector<source_location> at{{1, 11}, {0, 16}};
    const auto                         ranges = lsp::selection_ranges(text, at);
    REQUIRE(ranges.size() == 2);

    const auto name{chain_of(ranges[0])};
    REQUIRE(name.size() >= 4);
    CHECK(name.front() == "1:11-1:12");
    CHECK(name[1] == "1:11-1:16");
    CHECK(name.back() == "0:0-3:0");
    for (usize i{1}; i < name.size(); ++i) { CHECK(name[i] != name[i - 1]); }

    const auto type{chain_of(ranges[1])};
    CHECK(type.front() == "0:16-0:19");
}

TEST_CASE("A selection range still nests in a file that doesn't parse") {
    constexpr std::string_view         text{"const f = fn(): void {\n    let = ;\n    g(1);\n};\n"};
    const std::vector<source_location> at{{2, 6}};
    const auto                         ranges = lsp::selection_ranges(text, at);
    const auto                         chain{chain_of(ranges[0])};
    CHECK(chain.front() == "2:6-2:7");
    CHECK(chain.back() == "0:0-4:0");
}

TEST_CASE("ghoti lsp answers folding and selection ranges before any analysis") {
    lsp_session session;
    const auto  uri{lsp_session::document_uri("syntax_ranges.gh")};
    session.open(uri, "pub const f = fn(): i32 {\n    return ${one}1;\n};\n");

    const auto folds =
        session.request("textDocument/foldingRange", {{"textDocument", {{"uri", uri}}}});
    REQUIRE(folds["result"].size() == 1);
    CHECK(folds["result"][0]["startLine"] == 0);
    CHECK(folds["result"][0]["endLine"] == 1);

    const auto selections =
        session.request("textDocument/selectionRange",
                        {{"textDocument", {{"uri", uri}}},
                         {"positions", lsp::json::array({session.position("one")})}});
    REQUIRE(selections["result"].size() == 1);
    CHECK(chain_of(selections["result"][0]).front() == "1:11-1:12");

    const auto refused = session.request("textDocument/selectionRange",
                                         {{"textDocument", {{"uri", uri}}}, {"positions", 3}});
    CHECK(refused.contains("error"));
}

} // namespace ghoti::tests
