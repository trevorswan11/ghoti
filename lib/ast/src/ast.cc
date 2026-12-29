#include "ast/ast.hh"

#include <stdx/profiler.hh>

#include "ast/expression.hh"
#include "ast/statement.hh"
#include "support/arena.hh"

namespace ghoti::ast {

auto AST::borrow(ghoti::arena& arena) const -> AST {
    PROFILE_FUNCTION();
    AST out;
    out.nodes_            = nodes_;
    out.explicit_types_   = explicit_types_;
    out.doc_comments_     = doc_comments_;
    out.module_doc_       = module_doc_;
    out.borrow_regions_   = borrow_regions_;
    out.slice_regions_    = slice_regions_;
    out.type_region_args_ = type_region_args_;
    out.node_region_args_ = node_region_args_;
    out.set_arena(arena);

    // Sema rewrites these in place (cfg splicing, call targets), so they get their own copies now
    // rather than moving mid-analysis
    out.shared_nodes_.assign(nodes_.pool.size(), true);
    for (const auto id : nodes_.ids) {
        if (id.is<block_stmt>() || id.is<call_expr>() || id.is<struct_expr>() ||
            id.is<union_expr>() || id.is<enum_expr>()) {
            out.own_node(id.get_index());
        }
    }
    return out;
}

} // namespace ghoti::ast
