#include "compiler/syntax/keyword_docs.hh"

#include <algorithm>
#include <array>
#include <string_view>

#include <gsl/span>

#include <stdx/option.hh>

#include "compiler/syntax/keywords.hh"

namespace ghoti::syntax {

namespace {

// One row per entry, generated from the table the docs site renders
constexpr auto KEYWORD_DOCS{std::to_array<keyword_doc>({
#include "ghoti/keyword_rows.inc"
})};

[[nodiscard]] constexpr auto documented(std::string_view name) noexcept -> bool {
    return std::ranges::any_of(
        KEYWORD_DOCS, [&](const keyword_doc& row) { return row.keyword && row.name == name; });
}

static_assert(std::ranges::all_of(ALL_KEYWORDS, documented, &keyword_t::name),
              "Every keyword needs an entry in keywords.json");
static_assert(std::ranges::count(KEYWORD_DOCS, true, &keyword_doc::keyword) ==
                  static_cast<std::ptrdiff_t>(ALL_KEYWORDS.size()),
              "keywords.json describes a keyword the lexer doesn't have");

} // namespace

auto keyword_doc_of(std::string_view name) noexcept -> stdx::option<const keyword_doc&> {
    const auto it{std::ranges::find(KEYWORD_DOCS, name, &keyword_doc::name)};
    if (it == KEYWORD_DOCS.end()) { return stdx::none; }
    return *it;
}

auto all_keyword_docs() noexcept -> gsl::span<const keyword_doc> { return KEYWORD_DOCS; }

} // namespace ghoti::syntax
