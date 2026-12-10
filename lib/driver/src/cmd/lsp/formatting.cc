#include "driver/cmd/lsp/formatting.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/formatter.hh"
#include "compiler/syntax/parser.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"

namespace ghoti::lsp {

namespace {

// Each line of `text`, its line break included
[[nodiscard]] auto lines_of(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> lines;
    usize                         start{0};
    while (start < text.size()) {
        const auto end{text.find('\n', start)};
        const auto next{end == std::string_view::npos ? text.size() : end + 1};
        lines.emplace_back(stdx::string::substr(text, start, next - start));
        start = next;
    }
    return lines;
}

// Where `text` ends, as a client position
[[nodiscard]] auto end_of(std::string_view text) -> json {
    const auto last_break{text.rfind('\n')};
    const auto line{static_cast<usize>(std::ranges::count(text, '\n'))};
    const auto character{last_break == std::string_view::npos ? text.size()
                                                              : text.size() - last_break - 1};
    return client_position(text, {line, character});
}

// Single edit turning `source` into `formatted`, bounded by unchanged prefix/suffix lines
[[nodiscard]] auto changed_lines(std::string_view source, std::string_view formatted) -> json {
    const auto before{lines_of(source)};
    const auto after{lines_of(formatted)};
    const auto shorter{std::min(before.size(), after.size())};

    usize kept_start{0};
    usize kept_start_bytes{0};
    while (kept_start < shorter && before[kept_start] == after[kept_start]) {
        kept_start_bytes += before[kept_start].size();
        ++kept_start;
    }
    usize kept_end{0};
    usize kept_end_bytes{0};
    while (kept_start + kept_end < shorter &&
           before[before.size() - 1 - kept_end] == after[after.size() - 1 - kept_end]) {
        kept_end_bytes += before[before.size() - 1 - kept_end].size();
        ++kept_end;
    }

    const auto end =
        kept_end == 0 ? end_of(source) : json{{"line", before.size() - kept_end}, {"character", 0}};
    return {
        {"range", {{"start", {{"line", kept_start}, {"character", 0}}}, {"end", end}}},
        {"newText",
         std::string{stdx::string::substr(
             formatted, kept_start_bytes, formatted.size() - kept_start_bytes - kept_end_bytes)}},
    };
}

// Skips `ghoti fmt`'s post-format reparse check; the editor previews edits before saving
[[nodiscard]] auto format_document(std::string_view source_code, formatting_options opts)
    -> stdx::option<std::string> {
    syntax::parser parser{source_code};
    ghoti::arena   arena;
    ast::AST       ast;
    if (!parser.consume(ast, arena).empty()) { return stdx::none; }
    return ast::formatter::settled(ast, source_code, opts.max_width, opts.indent_spaces);
}

// The lines each top-level declaration covers, both ends included
struct root_lines {
    usize first;
    usize last;
};

// A parsed text and its top-level declarations' lines, or none when it doesn't parse
[[nodiscard]] auto roots_of(std::string_view text) -> stdx::option<std::vector<root_lines>> {
    syntax::parser parser{text};
    ghoti::arena   arena;
    ast::AST       ast;
    if (!parser.consume(ast, arena).empty()) { return stdx::none; }
    std::vector<root_lines> roots;
    for (const auto root : ast) {
        roots.push_back({ast.location_of(root).line, ast.end_location_of(root).line});
    }
    return roots;
}

// The text of the lines `first..end` of `lines`, `end` left out
[[nodiscard]] auto join(const std::vector<std::string_view>& lines, usize first, usize end)
    -> std::string {
    std::string out;
    for (usize i{first}; i < std::min(end, lines.size()); ++i) { out += lines[i]; }
    return out;
}

// The declarations `first..=last` of `roots` with what's written before them back to the one
// before, as a range of lines with the end left out
[[nodiscard]] auto
region_of(const std::vector<root_lines>& roots, usize first, usize last, usize line_count)
    -> std::pair<usize, usize> {
    const auto start{first == 0 ? usize{0} : roots[first - 1].last + 1};
    const auto end{last + 1 == roots.size() ? line_count : roots[last].last + 1};
    return {start, end};
}

} // namespace

auto format_range(std::string_view   source_code,
                  usize              first_line,
                  usize              last_line,
                  formatting_options opts) -> json {
    PROFILE_FUNCTION();
    const auto formatted{format_document(source_code, opts)};
    const auto before{formatted ? roots_of(source_code) : stdx::none};
    const auto after{before ? roots_of(*formatted) : stdx::none};
    // The formatter keeps every declaration, in order, so each matches its formatted self
    if (!after || before->size() != after->size()) { return nullptr; }

    stdx::option<usize> first;
    usize               last{0};
    for (usize i{0}; i < before->size(); ++i) {
        const auto& root{(*before)[i]};
        if (root.last < first_line || root.first > last_line) { continue; }
        if (!first) { first = i; }
        last = i;
    }
    if (!first) { return json::array(); }

    const auto source_lines{lines_of(source_code)};
    const auto formatted_lines{lines_of(*formatted)};
    const auto [start, end]{region_of(*before, *first, last, source_lines.size())};
    const auto [new_start, new_end]{region_of(*after, *first, last, formatted_lines.size())};

    // The document with only that region formatted, then the one edit that makes it
    auto patched{join(source_lines, 0, start)};
    patched += join(formatted_lines, new_start, new_end);
    patched += join(source_lines, end, source_lines.size());
    if (patched == source_code) { return json::array(); }
    return json::array({changed_lines(source_code, patched)});
}

auto format(std::string_view source_code, formatting_options opts) -> json {
    PROFILE_FUNCTION();
    const auto formatted{format_document(source_code, opts)};
    if (!formatted) { return nullptr; }
    if (*formatted == source_code) { return json::array(); }
    return json::array({changed_lines(source_code, *formatted)});
}

} // namespace ghoti::lsp
