#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "driver/cmd/lsp/formatting.hh"
#include "driver/cmd/lsp/json.hh"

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
