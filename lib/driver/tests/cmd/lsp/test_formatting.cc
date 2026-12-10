#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/formatting.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"

namespace ghoti::tests {

TEST_CASE("lsp::format generates LSP TextEdit array or nullptr") {
    SECTION("unformatted code returns a single TextEdit covering entire document") {
        constexpr std::string_view unformatted{"const y:i32=42;\n"};
        const auto                 edits = lsp::format(unformatted);
        REQUIRE(edits.is_array());
        REQUIRE(edits.size() == 1);
        CHECK(edits[0]["newText"] == "const y: i32 = 42;\n");
        CHECK(edits[0]["range"]["start"]["line"] == 0);
        CHECK(edits[0]["range"]["start"]["character"] == 0);
        CHECK(edits[0]["range"]["end"]["line"] == 1);
        CHECK(edits[0]["range"]["end"]["character"] == 0);
    }

    SECTION("already formatted code returns empty edits array") {
        constexpr std::string_view formatted{"const y: i32 = 42;\n"};
        const auto                 edits = lsp::format(formatted);
        REQUIRE(edits.is_array());
        CHECK(edits.empty());
    }

    SECTION("code with syntax error returns nullptr") {
        constexpr std::string_view invalid{"const broken = ;\n"};
        const auto                 edits = lsp::format(invalid);
        CHECK(edits.is_null());
    }
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("lsp::format edits only the lines formatting changed") {
    constexpr std::string_view source{"pub const a = 1;\n"
                                      "pub const b = fn(): i32 {\n"
                                      "return 2;\n"
                                      "};\n"
                                      "\n"
                                      "pub const c = 3;\n"};
    const auto                 edits = lsp::format(source);
    REQUIRE(edits.size() == 1);
    CHECK(edits[0]["range"]["start"].dump() == R"({"character":0,"line":2})");
    CHECK(edits[0]["range"]["end"].dump() == R"({"character":0,"line":3})");
    CHECK(edits[0]["newText"].get_as_opt<std::string>() == std::string{"    return 2;\n"});
}

TEST_CASE("lsp::format edits to the end of a document with no final line break") {
    const auto edits = lsp::format("pub const a = 1;\npub const b:i32=2;");
    REQUIRE(edits.size() == 1);
    CHECK(edits[0]["range"]["start"].dump() == R"({"character":0,"line":1})");
    CHECK(edits[0]["range"]["end"].dump() == R"({"character":18,"line":1})");
    CHECK(edits[0]["newText"].get_as_opt<std::string>() == std::string{"pub const b: i32 = 2;\n"});
}

} // namespace ghoti::tests

namespace ghoti::tests {

namespace {

// `text` after a formatting answer's edits, or none when it failed
[[nodiscard]] auto applied(std::string_view text, const lsp::json& edits)
    -> stdx::option<std::string> {
    if (edits.is_null()) { return stdx::none; }
    auto changes = lsp::json::array();
    for (usize i{0}; i < edits.size(); ++i) {
        changes.push_back({{"range", edits[i]["range"]},
                           {"text", edits[i]["newText"].get_as_opt<std::string>().value_or("")}});
    }
    return lsp::apply_content_changes(std::string{text}, changes).value();
}

constexpr std::string_view THREE{
    "const a=1;\n// about b\nconst b=2;\n\nconst c=fn():i32{\nreturn 3;\n};\n"};

} // namespace

TEST_CASE("Range formatting formats only the declarations on the range's lines") {
    CHECK(applied(THREE, lsp::format_range(THREE, 2, 2)) ==
          "const a=1;\n// about b\nconst b = 2;\n\nconst c=fn():i32{\nreturn 3;\n};\n");
    CHECK(applied(THREE, lsp::format_range(THREE, 5, 5)) ==
          "const a=1;\n// about b\nconst b=2;\n\nconst c = fn(): i32 {\n    return 3;\n};\n");
    CHECK(applied(THREE, lsp::format_range(THREE, 0, 6)) == applied(THREE, lsp::format(THREE)));
}

TEST_CASE("Range formatting between declarations or of formatted code changes nothing") {
    CHECK(lsp::format_range(THREE, 3, 3).empty());
    constexpr std::string_view formatted{"const a = 1;\nconst b = 2;\n"};
    CHECK(lsp::format_range(formatted, 0, 1).empty());
    CHECK(lsp::format_range("const broken = ;\n", 0, 0).is_null());
}

} // namespace ghoti::tests
