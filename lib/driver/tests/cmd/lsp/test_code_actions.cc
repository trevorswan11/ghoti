#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/code_actions.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

auto point_diagnostic(std::string code, std::string message) -> lsp::json {
    return {
        {"code", std::move(code)},
        {"message", std::move(message)},
        {
            "range",
            {
                {"start", {{"line", 0}, {"character", 5}}},
                {
                    "end",
                    {
                        {"line", 0},
                        {"character", 6},
                    },
                },
            },
        },
    };
}

} // namespace

TEST_CASE("code_actions offers a missing-semicolon quick fix") {
    const auto diagnostics =
        lsp::json::array({point_diagnostic("UNEXPECTED_TOKEN", "Expected ';', found 'pub'")});

    const auto actions = lsp::code_actions("file:///test.gh", diagnostics);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].at("title") == "Insert missing ';'");
    CHECK(actions[0].at("kind") == "quickfix");

    const auto& edits = actions[0].at("edit").at("changes").at("file:///test.gh");
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].at("newText") == ";");
    // Zero-width insertion right at the diagnostic's reported start
    CHECK(edits[0].at("range").at("start") == edits[0].at("range").at("end"));
    CHECK(edits[0].at("range").at("start").at("character") == 5);
}

TEST_CASE("code_actions offers each binding form as a missing-binding quick fix") {
    const auto diagnostics = lsp::json::array(
        {point_diagnostic("ILLEGAL_DECL_MODIFIERS",
                          "Exactly one of 'const', 'let' or 'let mut' may be used; found 0")});

    const auto actions = lsp::code_actions("file:///test.gh", diagnostics);
    REQUIRE(actions.size() == 3);
    const auto new_text = [&](std::size_t i) {
        return actions[i].at("edit").at("changes").at("file:///test.gh")[0].at("newText");
    };
    CHECK(actions[0].at("title") == "Add 'const'");
    CHECK(new_text(0) == "const ");
    CHECK(actions[1].at("title") == "Add 'let'");
    CHECK(new_text(1) == "let ");
    CHECK(actions[2].at("title") == "Add 'let mut'");
    CHECK(new_text(2) == "let mut ");
}

TEST_CASE("code_actions offers quick fixes for other unambiguous missing tokens") {
    const auto           spelling{GENERATE(as<std::string_view>{}, "}", ")", "]", ":", ",")};
    const auto           diagnostics = lsp::json::array({point_diagnostic(
        "UNEXPECTED_TOKEN", fmt::format("Expected '{}', found the end of input", spelling))});

    const auto actions = lsp::code_actions("file:///test.gh", diagnostics);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].at("title") == fmt::format("Insert missing '{}'", spelling));
    CHECK(actions[0].at("edit").at("changes").at("file:///test.gh")[0].at("newText") ==
          std::string{spelling});
}

TEST_CASE("code_actions skips diagnostics it has no known fix for") {
    const auto diagnostics = lsp::json::array(
        {point_diagnostic("ILLEGAL_DECL_MODIFIERS",
                          "Exactly one of 'const', 'let' or 'let mut' may be used; found 2"),
         point_diagnostic("SOME_OTHER_ERROR", "unrelated message")});

    CHECK(lsp::code_actions("file:///test.gh", diagnostics).empty());
}

TEST_CASE("code_actions handles several diagnostics at once, only fixing the known ones") {
    const auto diagnostics = lsp::json::array({
        point_diagnostic("UNEXPECTED_TOKEN", "Expected ';', found '}'"),
        point_diagnostic("UNEXPECTED_TOKEN", "Expected an identifier, found ';'"), // unsafe
    });

    const auto actions = lsp::code_actions("file:///test.gh", diagnostics);
    CHECK(actions.size() == 1);
}

TEST_CASE("capture_actions edits a closure's capture clause") {
    // A diagnostic on `line`, from the first `start` to the end of `end`
    const auto ranged{[](std::string      code,
                         std::string      message,
                         u32              line,
                         std::string_view text,
                         std::string_view start,
                         std::string_view end) -> lsp::json {
        const auto from{static_cast<u32>(text.find(start))};
        const auto to{static_cast<u32>(text.find(end) + end.size())};
        return {
            {"code", std::move(code)},
            {"message", std::move(message)},
            {"range",
             {{"start", {{"line", line}, {"character", from}}},
              {"end", {{"line", line}, {"character", to}}}}},
        };
    }};
    const auto edit_of{[](lsp::json_view action) {
        return action.at("edit").at("changes").at("file:///capture_actions.gh").at(0);
    }};

    SECTION("a stale copy can be shared or kept") {
        constexpr std::string_view  made{"    let get = fn(): i32 { return n; };"};
        constexpr std::string_view  written{"    n = 5;"};
        mod::overlay_loader         loader;
        const std::filesystem::path path{"capture_actions.gh"};
        CHECK(loader.add(path,
                         fmt::format("pub const f = fn(): i32 {{\n    let mut n: i32 = 1;\n{}\n{}\n"
                                     "    return get();\n}};\n",
                                     made,
                                     written)));
        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(path))};

        auto diagnostics = lsp::json::array();
        diagnostics.push_back(ranged("STALE_CAPTURE",
                                     "'n' was copied into 'get' when 'get' was made, so 'get' "
                                     "won't see this write",
                                     3,
                                     written,
                                     "n",
                                     "5"));
        const auto actions =
            lsp::capture_actions("file:///capture_actions.gh", *module, diagnostics);
        REQUIRE(actions.size() == 2);
        const auto body{static_cast<u32>(made.find('{'))};
        CHECK(edit_of(actions[0]).at("newText") == "|&n| ");
        CHECK(edit_of(actions[0]).at("range").at("start").at("character") == body);
        CHECK(edit_of(actions[1]).at("newText") == "|n| ");
    }

    SECTION("an escaping borrow becomes a copy") {
        constexpr std::string_view  returned{"    return fn(): i32 |&n| { return n; };"};
        mod::overlay_loader         loader;
        const std::filesystem::path path{"capture_actions.gh"};
        CHECK(loader.add(
            path,
            fmt::format("pub const f = fn(): auto {{\n    let mut n: i32 = 1;\n{}\n}};\n",
                        returned)));
        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(path))};

        auto diagnostics = lsp::json::array();
        diagnostics.push_back(ranged("ILLEGAL_CLOSURE_ESCAPE",
                                     "Closure borrows 'n' from its enclosing function and cannot "
                                     "be returned directly",
                                     2,
                                     returned,
                                     "fn(",
                                     "};"));
        const auto actions =
            lsp::capture_actions("file:///capture_actions.gh", *module, diagnostics);
        REQUIRE(actions.size() == 1);
        const auto entry{static_cast<u32>(returned.find("&n"))};
        CHECK(edit_of(actions[0]).at("newText") == "n");
        CHECK(edit_of(actions[0]).at("range").at("start").at("character") == entry);
        CHECK(edit_of(actions[0]).at("range").at("end").at("character") == entry + 2);
    }
}

} // namespace ghoti::tests
