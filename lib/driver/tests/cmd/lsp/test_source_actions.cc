#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/source_actions.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view URI{"file:///source_actions.gh"};

// `text` with the edits `action` makes to it, the last in the text first
[[nodiscard]] auto applied(const std::string& text, lsp::json_view action, std::string_view uri)
    -> std::string {
    const source_file                                  source{text};
    std::vector<std::tuple<usize, usize, std::string>> spans;
    for (const auto edit : action["edit"]["changes"][uri]) {
        const auto at{[&](std::string_view end) {
            const auto position{edit["range"][end]};
            // A column past the line's end is its end, as a client reads it
            const auto line{read<usize>(position["line"])};
            const auto width{source.line_text(line).value_or("").size()};
            return source.offset_of({line, std::min(read<usize>(position["character"]), width)});
        }};
        spans.emplace_back(at("start"), at("end"), read<std::string>(edit["newText"]));
    }
    std::ranges::sort(spans, std::greater{});
    auto out{text};
    for (const auto& [start, end, replacement] : spans) {
        out.replace(start, end - start, replacement);
    }
    return out;
}

// What a source action does to `source`, analyzed beside two files it can import
struct analyzed {
    std::string source;
    lsp::json   diagnostics;
    lsp::json   organize;
    lsp::json   fix_all;

    explicit analyzed(std::string_view text) : source{text} {
        mod::overlay_loader         loader;
        const std::filesystem::path path{"source_actions.gh"};
        CHECK(loader.add(path, source));
        CHECK(loader.add("alpha.gh", "pub const a = 1;\n"));
        CHECK(loader.add("beta.gh", "pub const b = 2;\n"));
        CHECK(loader.add("unused.gh", "pub const u = 3;\n"));
        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(path))};
        diagnostics = lsp::to_lsp_diagnostics(*module);
        organize    = lsp::organize_imports_action(*module, std::string{URI}, diagnostics);
        fix_all     = lsp::fix_all_action(std::string{URI}, diagnostics);
    }
};

} // namespace

TEST_CASE("organize imports sorts each run, libraries first, and drops repeats and unused ones") {
    const analyzed messy{
        "import \"beta.gh\" as beta;\n"
        "import \"unused.gh\" as unused;\n"
        "import std;\n"
        "import \"alpha.gh\" as alpha;\n"
        "\n"
        "pub const total = alpha.a + beta.b + @intFromBool(std.mem.is_valid_align(8));\n"};
    INFO(messy.diagnostics.dump());
    REQUIRE_FALSE(messy.organize.is_null());
    CHECK(messy.organize.value("kind", "") == "source.organizeImports");
    CHECK(applied(messy.source, messy.organize, URI) ==
          "import std;\n"
          "import \"alpha.gh\" as alpha;\n"
          "import \"beta.gh\" as beta;\n"
          "\n"
          "pub const total = alpha.a + beta.b + @intFromBool(std.mem.is_valid_align(8));\n");

    // Imports already in order are left alone, and a comment keeps two runs apart
    const analyzed tidy{"import \"beta.gh\" as beta;\n"
                        "// the rest\n"
                        "import \"alpha.gh\" as alpha;\n"
                        "pub const total = alpha.a + beta.b;\n"};
    CHECK(tidy.organize.is_null());

    // One unused name of an import doesn't take the rest of it along
    const analyzed taken{"import \"beta.gh\" as beta;\n"
                         "import \"alpha.gh\" as .{ .|a|, .a = |again| };\n"
                         "pub const total = a + beta.b;\n"};
    CHECK(taken.diagnostics.dump().contains("'again' is never used"));
    REQUIRE_FALSE(taken.organize.is_null());
    CHECK(applied(taken.source, taken.organize, URI) ==
          "import \"alpha.gh\" as .{ .|a|, .a = |again| };\n"
          "import \"beta.gh\" as beta;\n"
          "pub const total = a + beta.b;\n");
}

TEST_CASE("fix all applies every preferred fix of a file at once") {
    const analyzed broken{"pub const f = fn(): i32 {\n"
                          "    let total = 1;\n"
                          "    total = 2;\n"
                          "    let other = 3\n"
                          "    other = 4;\n"
                          "    return total + other;\n"
                          "};\n"};
    INFO(broken.diagnostics.dump());
    REQUIRE_FALSE(broken.fix_all.is_null());
    CHECK(broken.fix_all.value("kind", "") == "source.fixAll");
    const auto fixed{applied(broken.source, broken.fix_all, URI)};
    INFO(fixed);
    CHECK(fixed.contains("let mut total = 1;"));
    CHECK(fixed.contains("let mut other = 3;"));

    // A fix that is only one of several choices is left to be chosen
    const analyzed choice{"pub X = 5;\n"};
    CHECK(choice.fix_all.is_null());

    // Nothing wrong, nothing to do
    CHECK(analyzed{"pub const fine = 1;\n"}.fix_all.is_null());
}

TEST_CASE("ghoti lsp offers the source actions for a file, and only the kinds a client asks for") {
    tempdir dir{"session_source_actions"};
    dir.write("alpha.gh", "pub const a = 1;\n");
    dir.write("beta.gh", "pub const b = 2;\n");
    lsp_session session{{.workspace = dir.path}};
    const auto  uri{path_utils::path_to_uri(dir.path / "main.gh")};
    session.open(uri,
                 "import \"beta.gh\" as beta;\n"
                 "import \"alpha.gh\" as alpha;\n"
                 "pub const sum = alpha.a + beta.b;\n"
                 "pub const f = fn(): i32 {\n"
                 "    let total = 1;\n"
                 "    total = 2;\n"
                 "    return total;\n"
                 "};\n");
    const auto kinds_for{[&](lsp::json context) {
        const lsp::json start{{"line", 0}, {"character", 0}};
        const auto      listed = session.request("textDocument/codeAction",
                                                 {{"textDocument", {{"uri", uri}}},
                                                  {"range", {{"start", start}, {"end", start}}},
                                                  {"context", std::move(context)}});
        std::vector<std::string> kinds;
        for (const auto& action : listed["result"]) {
            kinds.emplace_back(action.value("kind", ""));
        }
        std::ranges::sort(kinds);
        return kinds;
    }};

    // Asked for by kind, a source action reads the diagnostics the file has, not the ones named
    const auto none = lsp::json::array();
    const auto only{[&](std::string_view kind) {
        return lsp::json{{"diagnostics", lsp::json{none.view()}},
                         {"only", lsp::json::array({lsp::json{kind}})}};
    }};
    CHECK(kinds_for(only("source")) ==
          std::vector<std::string>{"source.fixAll", "source.organizeImports"});
    CHECK(kinds_for(only("source.fixAll")) == std::vector<std::string>{"source.fixAll"});
    CHECK(kinds_for(only("quickfix")).empty());
    // Beside the fixes of what the cursor is on, they aren't listed
    CHECK(kinds_for({{"diagnostics", lsp::json{none.view()}}}).empty());
}

} // namespace ghoti::tests
