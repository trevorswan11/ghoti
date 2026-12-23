#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

TEST_CASE("offset_of finds byte offsets across lines") {
    constexpr std::string_view text{"abc\nde\nfghi"};
    CHECK(lsp::offset_of(text, {0, 0}) == 0);
    CHECK(lsp::offset_of(text, {0, 3}) == 3);  // end of line 0
    CHECK(lsp::offset_of(text, {1, 0}) == 4);  // start of line 1, past the '\n'
    CHECK(lsp::offset_of(text, {1, 2}) == 6);  // end of line 1
    CHECK(lsp::offset_of(text, {2, 4}) == 11); // end of the final, newline-less line
}

TEST_CASE("offset_of clamps out-of-range lines and columns to the text's end") {
    constexpr std::string_view text{"abc\nde"};
    CHECK(lsp::offset_of(text, {0, 100}) == 3); // column past line 0's end clamps to the '\n'
    CHECK(lsp::offset_of(text, {5, 0}) == 6);   // line past the last line clamps to text.size()
}

TEST_CASE("apply_content_changes replaces a single range in place") {
    const std::string text{"pub const x = 5;\n"};
    const auto        changes = lsp::json::array({{{"range",
                                                    {{"start", {{"line", 0}, {"character", 14}}},
                                                     {"end", {{"line", 0}, {"character", 15}}}}},
                                                   {"text", "42"}}});
    CHECK(lsp::apply_content_changes(text, changes).value() == "pub const x = 42;\n");
}

TEST_CASE("apply_content_changes applies multiple ranged edits in order") {
    const std::string text{"const a = 1;\nconst b = 2;\n"};
    const auto        changes = lsp::json::array({
        {{"range",
          {{"start", {{"line", 0}, {"character", 10}}}, {"end", {{"line", 0}, {"character", 11}}}}},
         {"text", "10"}},
        {{"range",
          {{"start", {{"line", 1}, {"character", 10}}}, {"end", {{"line", 1}, {"character", 11}}}}},
         {"text", "20"}},
    });
    CHECK(lsp::apply_content_changes(text, changes).value() == "const a = 10;\nconst b = 20;\n");
}

TEST_CASE("apply_content_changes falls back to a full replace when a change has no range") {
    const std::string text{"stale content"};
    const auto        changes = lsp::json::array({{{"text", "brand new content"}}});
    CHECK(lsp::apply_content_changes(text, changes).value() == "brand new content");
}

TEST_CASE("apply_content_changes and source_position refuse what isn't a change or position") {
    const auto error_of{[](const auto& result) { return result.error().code; }};
    CHECK(error_of(lsp::source_position("x", lsp::json{{"line", -1}, {"character", 0}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_of(lsp::source_position("x", lsp::json{{"line", 0}, {"character", 1.5}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_of(lsp::source_position("x", lsp::json{{"line", 0}})) ==
          lsp::error_code::INVALID_PARAMS);

    CHECK(error_of(lsp::apply_content_changes("x", lsp::json{{"text", "y"}})) ==
          lsp::error_code::INVALID_PARAMS);
    CHECK(error_of(lsp::apply_content_changes("x", lsp::json::array({{{"text", 5}}}))) ==
          lsp::error_code::INVALID_PARAMS);
    const auto backwards = lsp::json::array(
        {{{"range",
           {{"start", {{"line", 0}, {"character", 1}}}, {"end", {{"line", 0}, {"character", 0}}}}},
          {"text", ""}}});
    CHECK(error_of(lsp::apply_content_changes("xy", backwards)) == lsp::error_code::INVALID_PARAMS);
}

TEST_CASE("positions convert between bytes and the negotiated encoding") {
    // "😀" is four bytes and two UTF-16 units; "é" is two bytes and one unit
    constexpr std::string_view text{"a\xF0\x9F\x98\x80"
                                    "b\n\xC3\xA9x\n"};
    lsp::set_position_encoding(lsp::position_encoding::UTF16);
    CHECK(lsp::client_position(text, {0, 5}) == lsp::json{{"line", 0}, {"character", 3}});
    CHECK(lsp::client_position(text, {1, 2}) == lsp::json{{"line", 1}, {"character", 1}});
    CHECK(lsp::source_position(text, lsp::json{{"line", 0}, {"character", 3}})->column == 5);
    CHECK(lsp::source_position(text, lsp::json{{"line", 1}, {"character", 1}})->column == 2);
    // A column past the line's end stays past it
    CHECK(lsp::client_position(text, {0, 7}) == lsp::json{{"line", 0}, {"character", 5}});

    lsp::set_position_encoding(lsp::position_encoding::UTF8);
    CHECK(lsp::client_position(text, {0, 5}) == lsp::json{{"line", 0}, {"character", 5}});
    CHECK(lsp::source_position(text, lsp::json{{"line", 0}, {"character", 5}})->column == 5);
    lsp::set_position_encoding(lsp::position_encoding::UTF16);
}

TEST_CASE("apply_content_changes reads UTF-16 ranges on a line with an emoji") {
    lsp::set_position_encoding(lsp::position_encoding::UTF16);
    const std::string text{"const @\"\xF0\x9F\x98\x80\" = 5;\n"};
    const auto        changes = lsp::json::array({{{"range",
                                                    {{"start", {{"line", 0}, {"character", 14}}},
                                                     {"end", {{"line", 0}, {"character", 15}}}}},
                                                   {"text", "42"}}});
    CHECK(lsp::apply_content_changes(text, changes).value() ==
          "const @\"\xF0\x9F\x98\x80\" = 42;\n");
}

} // namespace ghoti::tests
