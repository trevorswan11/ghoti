#include "ast/span.hh"

#include <algorithm>

#include <stdx/option.hh>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "support/diagnostic.hh"

namespace ghoti::ast {

namespace {

// The operand `node` starts with, none for one that starts with a token of its own
[[nodiscard]] auto first_operand(const AST& tree, node_id node) -> stdx::option<node_id> {
    if (const auto e{tree.get_as_opt<call_expr>(node)}) { return node_id{e->function}; }
    if (const auto e{tree.get_as_opt<index_expr>(node)}) { return node_id{e->array}; }
    if (const auto e{tree.get_as_opt<dot_expr>(node)}) { return node_id{e->object}; }
    if (const auto e{tree.get_as_opt<binary_expr>(node)}) { return node_id{e->lhs}; }
    if (const auto e{tree.get_as_opt<assignment_expr>(node)}) { return node_id{e->lhs}; }
    if (const auto e{tree.get_as_opt<unwrap_expr>(node)}) { return node_id{e->operand}; }
    if (const auto e{tree.get_as_opt<with_expr>(node)}) { return node_id{e->base}; }
    if (const auto e{tree.get_as_opt<initializer_expr>(node)}) {
        return e->object_type.transform([](expr_handle typed) { return node_id{typed}; });
    }
    if (const auto e{tree.get_as_opt<range_expr>(node)}) {
        return e->lhs.transform([](expr_handle low) { return node_id{low}; });
    }
    return stdx::none;
}

} // namespace

auto expression_span(const AST& tree, node_id node) -> source_span {
    const auto end{tree.end_location_of(node)};
    const auto written{tree.location_of(node)};
    while (const auto first{first_operand(tree, node)}) { node = *first; }
    return {std::min(tree.location_of(node), written), end};
}

auto starts_in_parens(const AST& tree, node_id node) -> bool {
    while (tree.paren_depth_of(node) == 0) {
        const auto first{first_operand(tree, node)};
        if (!first) { return false; }
        node = *first;
    }
    return true;
}

} // namespace ghoti::ast
