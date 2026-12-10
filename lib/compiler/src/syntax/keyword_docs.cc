#include "compiler/syntax/keyword_docs.hh"

#include <algorithm>
#include <array>
#include <string_view>

#include <gsl/span>

#include <stdx/option.hh>


namespace ghoti::syntax {

namespace {

constexpr auto KEYWORD_DOCS{std::to_array<keyword_doc>({
#include "ghoti/keyword_rows.inc"
})};

} // namespace

auto keyword_doc_of(std::string_view name) noexcept -> stdx::option<const keyword_doc&> {
    const auto it{std::ranges::find(KEYWORD_DOCS, name, &keyword_doc::name)};
    if (it == KEYWORD_DOCS.end()) { return stdx::none; }
    return *it;
}

auto all_keyword_docs() noexcept -> gsl::span<const keyword_doc> { return KEYWORD_DOCS; }

} // namespace ghoti::syntax
