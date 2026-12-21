#pragma once

#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>

namespace ghoti::ast {

// An attribute as the table shared with the docs site describes it
struct attribute_doc {
    std::string_view name;
    std::string_view signature; // For tooling, e.g. `visibility(builtin.Visibility)`
    std::string_view doc;       // Markdown
};

[[nodiscard]] auto attribute_doc_of(std::string_view name) noexcept
    -> stdx::option<const attribute_doc&>;
[[nodiscard]] auto all_attribute_docs() noexcept -> gsl::span<const attribute_doc>;

} // namespace ghoti::ast
