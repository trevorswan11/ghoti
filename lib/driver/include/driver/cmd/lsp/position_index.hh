#pragma once

#include <string_view>

#include <stdx/option.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The indexed name whose text holds `target`, written as an expression or as a type
[[nodiscard]] auto name_at(const mod::module_t& module, source_location target)
    -> stdx::option<const sema::index::occurrence&>;

// The same, when it's an expression's identifier
[[nodiscard]] auto identifier_at(const mod::module_t& module, source_location target)
    -> stdx::option<ast::node_id>;

// The innermost expression analysis typed whose text holds `target`
[[nodiscard]] auto expression_at(const mod::module_t& module, source_location target)
    -> stdx::option<ast::node_id>;

// The text an expression covers, which for one written after its first operand starts at that
// operand rather than at the operator the tree records
[[nodiscard]] auto expression_span(const ast::AST& tree, ast::node_id node) -> source_span;

// What analysis typed a name as
[[nodiscard]] auto type_of(const mod::module_t& module, const sema::index::occurrence& name)
    -> stdx::option<sema::type&>;

// A name as its module spells it
[[nodiscard]] auto spelling_of(const mod::module_t& module, const sema::index::occurrence& name)
    -> std::string_view;

} // namespace ghoti::lsp
