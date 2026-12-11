#include "compiler/sema/suppressions.hh"

#include <algorithm>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token_type.hh"

namespace ghoti::sema {

namespace {

enum class directive_kind : u8 {
    LINE,
    NEXT_LINE,
    BEGIN,
    END,
};

struct directive {
    directive_kind           kind;
    std::vector<std::string> families;
};

[[nodiscard]] auto trimmed(std::string_view text) -> std::string_view {
    const auto start{text.find_first_not_of(" \t")};
    if (start == std::string_view::npos) { return {}; }
    return text.substr(start, text.find_last_not_of(" \t") - start + 1);
}

// The `NOLINT` a comment's text holds, if any
[[nodiscard]] auto directive_in(std::string_view comment) -> stdx::option<directive> {
    constexpr std::string_view MARK{"NOLINT"};
    const auto                 at{comment.find(MARK)};
    if (at == std::string_view::npos) { return stdx::none; }
    auto rest{comment.substr(at + MARK.size())};

    directive found{.kind = directive_kind::LINE, .families = {}};
    for (const auto& [suffix, kind] :
         {std::pair{std::string_view{"NEXTLINE"}, directive_kind::NEXT_LINE},
          std::pair{std::string_view{"BEGIN"}, directive_kind::BEGIN},
          std::pair{std::string_view{"END"}, directive_kind::END}}) {
        if (rest.starts_with(suffix)) {
            found.kind = kind;
            rest.remove_prefix(suffix.size());
            break;
        }
    }

    // `(unused, deprecated)`, or nothing for every warning
    if (rest.starts_with('(')) {
        const auto close{rest.find(')')};
        if (close == std::string_view::npos) { return stdx::none; }
        for (const auto part : rest.substr(1, close - 1) | std::views::split(',')) {
            const auto name{trimmed(std::string_view{part})};
            if (!name.empty()) { found.families.emplace_back(name); }
        }
    } else if (!rest.empty() && rest.front() != ' ' && rest.front() != '\t') {
        // `NOLINTED` and the like aren't directives
        return stdx::none;
    }
    return found;
}

} // namespace

auto warning_family(error code) noexcept -> stdx::option<std::string_view> {
    switch (code) {
    case error::UNUSED_DECLARATION:      return std::string_view{"unused"};
    case error::DEPRECATED_USE:          return std::string_view{"deprecated"};
    case error::ALIASED_MUTABLE_CAPTURE: return std::string_view{"aliased-capture"};
    default:                             return stdx::none;
    }
}

auto suppressions::of(std::string_view source) -> suppressions {
    PROFILE_FUNCTION();
    suppressions out;
    if (!source.contains("NOLINT")) { return out; }

    std::vector<range> open;
    syntax::lexer      lexer{source};
    for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
         token = lexer.advance()) {
        if (token.type != syntax::token_type_t::COMMENT) { continue; }
        auto found{directive_in(token.slice)};
        if (!found) { continue; }
        switch (found->kind) {
        case directive_kind::LINE:
            out.ranges_.push_back({token.line, token.line, std::move(found->families)});
            break;
        case directive_kind::NEXT_LINE:
            out.ranges_.push_back({token.line + 1, token.line + 1, std::move(found->families)});
            break;
        case directive_kind::BEGIN:
            open.push_back(
                {token.line, std::numeric_limits<usize>::max(), std::move(found->families)});
            break;
        case directive_kind::END:
            // Closes the block it names, or the last one opened
            if (open.empty()) { break; }
            auto closed{
                std::ranges::find(open.rbegin(), open.rend(), found->families, &range::families)};
            if (closed == open.rend()) { closed = open.rbegin(); }
            closed->last = token.line;
            out.ranges_.push_back(std::move(*closed));
            open.erase(std::next(closed).base());
            break;
        }
    }
    // A block never closed runs to the end of the file
    for (auto& unclosed : open) { out.ranges_.push_back(std::move(unclosed)); }
    return out;
}

auto suppressions::suppresses(usize line, error code) const -> bool {
    const auto family{warning_family(code)};
    if (!family) { return false; }
    return std::ranges::any_of(ranges_, [&](const range& r) {
        return r.first <= line && line <= r.last &&
               (r.families.empty() || std::ranges::contains(r.families, *family));
    });
}

} // namespace ghoti::sema
