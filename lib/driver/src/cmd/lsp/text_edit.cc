#include "driver/cmd/lsp/text_edit.hh"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"
#include "support/unicode.hh"

namespace ghoti::lsp {

auto offset_of(std::string_view text, source_location pos) -> usize {
    usize offset{0};
    for (usize line{0}; line < pos.line; ++line) {
        const auto newline{text.find('\n', offset)};
        if (newline == std::string_view::npos) { return text.size(); }
        offset = newline + 1;
    }
    const auto line_end{text.find('\n', offset)};
    const auto line_len{(line_end == std::string_view::npos ? text.size() : line_end) - offset};
    return offset + std::min(pos.column, line_len);
}

auto collapse_whitespace(std::string_view text) -> std::string {
    std::string out;
    bool        spaced{false};
    for (const char c : text) {
        const bool space{std::isspace(static_cast<u8>(c)) != 0};
        if (space && spaced) { continue; }
        out += space ? ' ' : c;
        spaced = space;
    }
    return out;
}

namespace {

// Compiler locations count bytes, like UTF-8; clients count UTF-16 units unless told otherwise.
// Atomic since the analysis worker converts diagnostics while `initialize` may still be setting it
std::atomic<position_encoding> negotiated_encoding{position_encoding::UTF16};

[[nodiscard]] auto line_text(std::string_view text, usize line) -> std::string_view {
    const auto start{offset_of(text, {line, 0})};
    const auto end{text.find('\n', start)};
    auto       result{stdx::string::substr(
        text, start, end == std::string_view::npos ? std::string_view::npos : end - start)};
    if (result.ends_with('\r')) { result.remove_suffix(1); }
    return result;
}

// The client's `character` for byte `column` of `line`, a column past its end staying past it
[[nodiscard]] auto client_character(std::string_view line, usize column) -> usize {
    if (negotiated_encoding == position_encoding::UTF8) { return column; }
    return utf16_length(stdx::string::substr(line, 0, std::min(column, line.size()))) +
           (column > line.size() ? column - line.size() : 0);
}

// Reads a position's line and character, then finds the column in the line `line_of` gives
template <typename LineOf>
[[nodiscard]] auto read_position(json_view position, const LineOf& line_of)
    -> request_result<source_location> {
    const auto read{[&](std::string_view key) -> request_result<usize> {
        if (const auto value{position.member(key).get_as_opt<usize>()}) { return *value; }
        return invalid_params(fmt::format("a position's '{}' is a non-negative integer", key));
    }};
    const auto line{TRY(read("line"))};
    const auto character{TRY(read("character"))};
    if (negotiated_encoding == position_encoding::UTF8) { return source_location{line, character}; }
    return source_location{line, byte_offset_of_utf16(line_of(line), character)};
}

[[nodiscard]] auto line_of(const source_file& source, usize line) -> std::string_view {
    return source.line_text(line).value_or(std::string_view{});
}

} // namespace

auto set_position_encoding(position_encoding encoding) noexcept -> void {
    negotiated_encoding.store(encoding, std::memory_order_relaxed);
}

auto position_encoding_name(position_encoding encoding) noexcept -> std::string_view {
    return encoding == position_encoding::UTF8 ? "utf-8" : "utf-16";
}

auto empty_source() -> const source_file& {
    static const source_file empty{std::string{}};
    return empty;
}

auto offset_of(const source_file& source, source_location pos) -> usize {
    return source.offset_of(pos);
}

auto client_position(std::string_view text, source_location loc) -> json {
    return {{"line", loc.line},
            {"character", client_character(line_text(text, loc.line), loc.column)}};
}

auto client_position(const source_file& source, source_location loc) -> json {
    return {{"line", loc.line},
            {"character", client_character(line_of(source, loc.line), loc.column)}};
}

auto source_position(std::string_view text, json_view position) -> request_result<source_location> {
    return read_position(position, [&](usize line) { return line_text(text, line); });
}

auto source_position(const source_file& source, json_view position)
    -> request_result<source_location> {
    return read_position(position, [&](usize line) { return line_of(source, line); });
}

auto apply_content_changes(std::string text, json_view changes) -> request_result<std::string> {
    PROFILE_FUNCTION();
    if (!changes.is_array()) { return invalid_params("contentChanges is an array"); }
    for (const auto change : changes) {
        const auto replacement{change.member("text").get_as_opt<std::string>()};
        if (!replacement) { return invalid_params("a content change's text is a string"); }
        if (!change.contains("range")) {
            text = *replacement;
            continue;
        }

        const auto range{change.member("range")};
        const auto start{offset_of(text, TRY(source_position(text, range.member("start"))))};
        const auto end{offset_of(text, TRY(source_position(text, range.member("end"))))};
        if (end < start) {
            return invalid_params("a content change's range ends before it starts");
        }
        text.replace(start, end - start, *replacement);
    }
    return text;
}

} // namespace ghoti::lsp
