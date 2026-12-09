#pragma once

#include <array>
#include <string_view>

#include <gsl/span>

#include <stdx/enum.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/syntax/token_type.hh"

namespace ghoti::syntax {

// Every `@builtin` but the special forms `@cfg` / `@cfgValue`, which the parser handles itself.
// They all lex as one `token_type_t::BUILTIN`; the spelling says which
enum class builtin_t : u8 {
#define GHOTI_BUILTIN(id, spelling) id,
#include "ghoti/builtin_names.inc"
#undef GHOTI_BUILTIN
};

// A builtin's spelling and kind
struct builtin_def {
    std::string_view name;
    builtin_t        kind;
};

namespace builtins {

constexpr typed_identifier CFG{"@cfg", token_type_t::BUILTIN_CFG};
constexpr typed_identifier CFG_VALUE{"@cfgValue", token_type_t::BUILTIN_CFG_VALUE};

constexpr std::array SPECIAL_FORMS{CFG, CFG_VALUE};

} // namespace builtins

// Every `@builtin` spelling, generated from the builtin table the docs site renders
constexpr std::array ALL_BUILTINS{
#define GHOTI_BUILTIN(id, spelling) builtin_def{spelling, builtin_t::id},
#include "ghoti/builtin_names.inc"
#undef GHOTI_BUILTIN
};

[[nodiscard]] auto builtin_name(builtin_t builtin) noexcept -> std::string_view;
[[nodiscard]] auto builtin_from_name(std::string_view name) noexcept -> stdx::option<builtin_t>;
// A `@builtin` or special form's token type
[[nodiscard]] auto builtin_token_opt(std::string_view name) noexcept -> stdx::option<token_type_t>;

// A builtin or special form as the table shared with the docs site describes it
struct builtin_doc {
    std::string_view name;
    std::string_view signature;
    std::string_view section;
    std::string_view doc; // Markdown
};

[[nodiscard]] auto builtin_doc_of(std::string_view name) noexcept
    -> stdx::option<const builtin_doc&>;
[[nodiscard]] auto all_builtin_docs() noexcept -> gsl::span<const builtin_doc>;

} // namespace ghoti::syntax
