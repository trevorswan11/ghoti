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

// The one edit that turns `source` into `formatted`, spanning only the lines between the ones both
// start and end with, so a small change doesn't send the whole document back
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

// `ghoti fmt` also checks that the formatted text parses to the same tree. The editor shows the
// edit before anything is saved, so it skips that second parse
[[nodiscard]] auto format_document(std::string_view source_code, formatting_options opts)
    -> stdx::option<std::string> {
    syntax::parser parser{source_code};
    ghoti::arena   arena;
    ast::AST       ast;
    if (!parser.consume(ast, arena).empty()) { return stdx::none; }
    return ast::formatter::settled(ast, source_code, opts.max_width, opts.indent_spaces);
}

} // namespace

auto format(std::string_view source_code, formatting_options opts) -> json {
    PROFILE_FUNCTION();
    const auto formatted{format_document(source_code, opts)};
    if (!formatted) { return nullptr; }
    if (*formatted == source_code) { return json::array(); }
    return json::array({changed_lines(source_code, *formatted)});
}

} // namespace ghoti::lsp
