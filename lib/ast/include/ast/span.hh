#pragma once

#include "ast/id.hh"
#include "support/diagnostic.hh"

namespace ghoti::ast {

class AST;

// The text an expression covers, the parentheses around it aside
[[nodiscard]] auto expression_span(const AST& tree, node_id node) -> source_span;

// Whether `node`, or what is written first in it, is in parentheses that its span leaves out
[[nodiscard]] auto starts_in_parens(const AST& tree, node_id node) -> bool;

} // namespace ghoti::ast
