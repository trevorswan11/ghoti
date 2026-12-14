#include "compiler/ast/attribute_docs.hh"

#include <algorithm>
#include <array>
#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>

namespace ghoti::ast {

namespace {

constexpr auto ATTRIBUTE_DOCS{std::to_array<attribute_doc>({
#include "ghoti/attribute_rows.inc"
})};

} // namespace

auto attribute_doc_of(std::string_view name) noexcept -> stdx::option<const attribute_doc&> {
    const auto it{std::ranges::find(ATTRIBUTE_DOCS, name, &attribute_doc::name)};
    if (it == ATTRIBUTE_DOCS.end()) { return stdx::none; }
    return *it;
}

auto all_attribute_docs() noexcept -> gsl::span<const attribute_doc> { return ATTRIBUTE_DOCS; }

} // namespace ghoti::ast
