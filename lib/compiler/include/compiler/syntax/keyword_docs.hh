#pragma once

#include <string_view>

#include <gsl/span>

#include <stdx/option.hh>

namespace ghoti::syntax {

// A keyword, integer type family or worded operator as the table shared with the docs site says
struct keyword_doc {
    std::string_view name;
    std::string_view section;
    std::string_view doc; // Markdown
    bool             keyword;
};

[[nodiscard]] auto keyword_doc_of(std::string_view name) noexcept
    -> stdx::option<const keyword_doc&>;
[[nodiscard]] auto all_keyword_docs() noexcept -> gsl::span<const keyword_doc>;

} // namespace ghoti::syntax
