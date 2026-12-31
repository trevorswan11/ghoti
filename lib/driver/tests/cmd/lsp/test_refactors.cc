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

#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/refactors.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view URI{"file:///refactors.gh"};

// What `source` reports as errors, and the refactors offered where `selected` is written
struct refactored {
    std::string              source;
    std::vector<std::string> errors;
    lsp::json                actions;

    refactored(std::string_view text, std::string_view selected, bool cursor = false)
        : source{text} {
        mod::overlay_loader         loader;
        const std::filesystem::path path{"refactors.gh"};
        CHECK(loader.add(path, source));
        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(path))};
        for (const auto diagnostic : lsp::to_lsp_diagnostics(*module)) {
            if (diagnostic.value("severity", 0) == 1) {
                errors.emplace_back(diagnostic.value("message", ""));
            }
        }

        const auto at{source.find(selected)};
        REQUIRE(at != std::string::npos);
        const source_file file{source};
        const auto        start{file.location_of(at)};
        const auto        end{cursor ? start : file.location_of(at + selected.size())};
        actions = lsp::refactor_actions(session->get_manager(),
                                        session->get_ctx().user_type_names,
                                        *module,
                                        std::string{URI},
                                        {start, end});
    }

    [[nodiscard]] auto titles() const -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto action : actions) { out.emplace_back(action.value("title", "")); }
        return out;
    }

    // The source after the refactor titled `title`, which must leave it without errors
    [[nodiscard]] auto after(std::string_view title) const -> std::string {
        INFO(actions.dump());
        for (const auto action : actions) {
            if (action.value("title", "") != title) { continue; }
            const source_file                                  file{source};
            std::vector<std::tuple<usize, usize, std::string>> spans;
            for (const auto edit : action["edit"]["changes"][URI]) {
                const auto at{[&](std::string_view end) {
                    const auto position{edit["range"][end]};
                    return file.offset_of(
                        {read<usize>(position["line"]), read<usize>(position["character"])});
                }};
                spans.emplace_back(at("start"), at("end"), read<std::string>(edit["newText"]));
            }
            std::ranges::sort(spans, std::greater{});
            auto out{source};
            for (const auto& [start, end, text] : spans) { out.replace(start, end - start, text); }

            const refactored again{out, out.substr(0, 1), true};
            INFO(out);
            CHECK(again.errors == std::vector<std::string>{});
            return out;
        }
        FAIL("no refactor is titled " << title);
        return source;
    }
};

constexpr std::string_view SUMS{"const scale = fn(n: i32, by: i32): i32 {\n"
                                "    let doubled = n * 2;\n"
                                "    return doubled + by * (n + 1);\n"
                                "};\n"
                                "pub const main = fn(): i32 { return scale(1, 2); };\n"};

} // namespace

TEST_CASE("a selected expression is extracted to a variable before its statement") {
    const refactored on{SUMS, "by * (n + 1)"};
    const auto       out{on.after("Extract to a variable")};
    CHECK(out.contains("    let extracted = by * (n + 1);\n    return doubled + extracted;\n"));

    // A name already in scope isn't taken again
    const refactored taken{"pub const f = fn(extracted: i32): i32 {\n"
                           "    return extracted + (1 + 2);\n"
                           "};\n",
                           "1 + 2"};
    CHECK(taken.after("Extract to a variable")
              .contains("    let extracted2 = 1 + 2;\n    return extracted + (extracted2);\n"));

    // Part of an expression, or a whole statement, isn't one to extract
    CHECK(refactored{SUMS, "by * (n"}.titles().empty());
}

TEST_CASE("a selected expression is extracted to a function of the locals it reads") {
    const refactored on{SUMS, "by * (n + 1)"};
    const auto       out{on.after("Extract to a function")};
    CHECK(out.starts_with("const extracted = fn(by: i32, n: i32): i32 {\n"
                          "    return by * (n + 1);\n"
                          "};\n"
                          "\n"
                          "const scale = fn("));
    CHECK(out.contains("    return doubled + extracted(by, n);\n"));
}

TEST_CASE("a local is inlined into each of its uses, and its declaration removed") {
    const refactored on{SUMS, "doubled = n * 2", true};
    const auto       out{on.after("Inline 'doubled'")};
    CHECK(out.contains("fn(n: i32, by: i32): i32 {\n    return (n * 2) + by * (n + 1);\n};"));

    // From a use too, and a call needs no parentheses
    const refactored call{"const one = fn(): i32 { return 1; };\n"
                          "pub const f = fn(): i32 {\n"
                          "    const got = one();\n"
                          "    return got + got;\n"
                          "};\n",
                          "got + got",
                          true};
    CHECK(call.after("Inline 'got'").contains("    return one() + one();\n"));

    // A `let mut` may have changed between its uses
    const refactored changed{"pub const f = fn(): i32 {\n"
                             "    let mut n = 1;\n"
                             "    n = 2;\n"
                             "    return n;\n"
                             "};\n",
                             "n = 1",
                             true};
    CHECK(changed.titles().empty());
}

TEST_CASE("an initializer is filled with the fields it leaves out") {
    constexpr std::string_view BOX{"const Box = struct { w: i32, h: i32, depth: i32 = 1 };\n"};
    const refactored           some{
        std::string{BOX} + "pub const f = fn(): Box { return Box{ .w = 1 }; };\n", ".w = 1", true};
    CHECK(
        some.after("Fill in the missing fields").contains("return Box{ .w = 1, .h = undefined };"));

    const refactored none{
        std::string{BOX} + "pub const f = fn(): Box { return Box{}; };\n", "Box{}", true};
    CHECK(none.after("Fill in the missing fields")
              .contains("return Box{ .w = undefined, .h = undefined };"));

    const refactored full{std::string{BOX} +
                              "pub const f = fn(): Box { return Box{ .w = 1, .h = 2 }; };\n",
                          ".w = 1",
                          true};
    CHECK(full.titles().empty());
}

TEST_CASE("an impl block is given every method its interface leaves without a body") {
    const refactored on{"const Shape = interface {\n"
                        "    pub const area = fn(&self): i32;\n"
                        "    pub const sides = fn(&self): i32;\n"
                        "    pub const twice = fn(&self): i32 { return self.area() * 2; };\n"
                        "};\n"
                        "const Box = struct { w: i32 };\n"
                        "impl Shape for Box {\n"
                        "    pub const area = fn(&self): i32 { return self.w; };\n"
                        "}\n",
                        "impl Shape for Box",
                        true};
    CHECK(on.errors.size() == 1);
    const auto out{on.after("Implement the missing members")};
    CHECK(out.contains("    pub const area = fn(&self): i32 { return self.w; };\n"
                       "    pub const sides = fn(&self): i32 {\n"
                       "        unreachable;\n"
                       "    };\n"
                       "}\n"));
    CHECK_FALSE(out.contains("twice = fn(&self): i32 {\n        unreachable"));
}

TEST_CASE("an impl of an interface an import takes, written on one line, is given its methods") {
    const refactored on{"pub const Shape = interface { pub const area = fn(&self): i32; };\n"
                        "import \"refactors.gh\" as .{ .Shape = |Form| };\n"
                        "const Box = struct { w: i32 };\n"
                        "impl Form for Box {\n"
                        "}\n",
                        "impl Form for Box",
                        true};
    CHECK(on.after("Implement the missing members")
              .contains("impl Form for Box {\n    pub const area = fn(&self): i32 {\n"));
}

TEST_CASE("an if chain comparing one value becomes a match") {
    const refactored on{"const Color = enum { red, green, blue };\n"
                        "pub const f = fn(c: Color): i32 {\n"
                        "    if (c == .red) {\n"
                        "        return 1;\n"
                        "    } else if (c == .green) {\n"
                        "        return 2;\n"
                        "    } else {\n"
                        "        return 3;\n"
                        "    }\n"
                        "};\n",
                        "if (c == .red)",
                        true};
    const auto       out{on.after("Convert to a 'match'")};
    CHECK(out.contains("    match (c) {\n"
                       "        .red => {\n"
                       "        return 1;\n"
                       "    },\n"
                       "        .green => {\n"
                       "        return 2;\n"
                       "    },\n"
                       "        _ => {\n"
                       "        return 3;\n"
                       "    },\n"
                       "    }\n"));

    // One comparison isn't a chain, and neither are two of different values
    const refactored single{"pub const f = fn(a: i32): i32 {\n"
                            "    if (a == 1) { return 1; }\n"
                            "    return 0;\n"
                            "};\n",
                            "if (a == 1)",
                            true};
    CHECK(single.titles().empty());
    const refactored mixed{"pub const f = fn(a: i32, b: i32): i32 {\n"
                           "    if (a == 1) { return 1; } else if (b == 2) { return 2; }\n"
                           "    return 0;\n"
                           "};\n",
                           "if (a == 1)",
                           true};
    CHECK(mixed.titles().empty());
}

TEST_CASE("ghoti lsp offers the refactors for a selection") {
    const auto  uri{lsp_session::document_uri("session_refactors.gh")};
    lsp_session session;
    session.open(uri, "pub const f = fn(n: i32): i32 {\n    return ${from}n * 2$to + 1;\n};\n");
    const auto listed = session.request(
        "textDocument/codeAction",
        {{"textDocument", {{"uri", uri}}},
         {"range", {{"start", session.position("from")}, {"end", session.position("to")}}},
         {"context",
          {{"diagnostics", lsp::json::array()}, {"only", lsp::json::array({"refactor"})}}}});
    std::vector<std::string> titles;
    for (const auto& action : listed["result"]) { titles.emplace_back(action.value("title", "")); }
    CHECK(titles == std::vector<std::string>{"Extract to a variable", "Extract to a function"});
}

} // namespace ghoti::tests
