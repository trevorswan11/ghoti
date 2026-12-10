#include <algorithm>
#include <array>
#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>

#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/token_type.hh"

namespace ghoti::syntax {

namespace {

// One row per builtin, generated from the table the docs site renders
constexpr auto BUILTIN_DOCS{std::to_array<builtin_doc>({
#include "ghoti/builtin_rows.inc"
})};

[[nodiscard]] constexpr auto documented(std::string_view name) noexcept -> bool {
    return std::ranges::contains(BUILTIN_DOCS, name, &builtin_doc::name);
}

static_assert(std::ranges::all_of(ALL_BUILTINS, documented, &builtin_def::name),
              "Every builtin needs an entry in builtins.json");
static_assert(std::ranges::all_of(builtins::SPECIAL_FORMS, documented, &typed_identifier::name),
              "Every special form needs an entry in builtins.json");
static_assert(BUILTIN_DOCS.size() == ALL_BUILTINS.size() + builtins::SPECIAL_FORMS.size(),
              "builtins.json describes a builtin the compiler doesn't have");

} // namespace

auto builtin_doc_of(std::string_view name) noexcept -> stdx::option<const builtin_doc&> {
    const auto it{std::ranges::find(BUILTIN_DOCS, name, &builtin_doc::name)};
    if (it == BUILTIN_DOCS.end()) { return stdx::none; }
    return *it;
}

auto all_builtin_docs() noexcept -> gsl::span<const builtin_doc> { return BUILTIN_DOCS; }

} // namespace ghoti::syntax
