#pragma once

#include <string_view>
#include <vector>

#include <stdx/option.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/module/sema/side_tables.hh"

namespace ghoti::sema {

// One parameter as a callable declaration wrote it: its name and, when it has one, its default's
// source text
struct callable_param {
    std::string_view name;
    std::string_view default_value;
};

// Where the symbol's declaration is written, once its module is indexed
[[nodiscard]] auto declaration_of(const index::symbol_ref& symbol) -> stdx::option<declaration_ref>;

// The declaration the name written at `id` in `m` stands for
[[nodiscard]] auto declaration_at(const mod::module_t& m, ast::node_id id)
    -> stdx::option<declaration_ref>;
[[nodiscard]] auto declaration_at(const mod::module_t& m, ast::explicit_type_id id)
    -> stdx::option<declaration_ref>;

// The parameters a callable declaration wrote down, following aliases (`f: Callback`,
// `const g = mod.f;`) across modules. `none` when the declaration isn't a named callable.
[[nodiscard]] auto callable_params(const declaration_ref& declaration)
    -> stdx::option<std::vector<callable_param>>;

} // namespace ghoti::sema
