#include "driver/cmd/lsp/position_index.hh"

#include <algorithm>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/types/type.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

auto name_at(const mod::module_t& module, source_location target)
    -> stdx::option<const sema::index::occurrence&> {
    return module.index.at(target);
}

auto identifier_at(const mod::module_t& module, source_location target)
    -> stdx::option<ast::node_id> {
    const auto found{name_at(module, target)};
    return found ? found->node() : stdx::none;
}

auto expression_at(const mod::module_t& module, source_location target)
    -> stdx::option<ast::node_id> {
    PROFILE_FUNCTION();
    const auto&                tree{module.ast};
    stdx::option<ast::node_id> innermost;
    source_span                held{};
    for (const auto id : tree.all_nodes()) {
        if (id.get_kind() >= ast::node_kind::BLOCK_STATEMENT || !module.has_sema_type(id)) {
            continue;
        }
        const source_span span{tree.location_of(id), tree.end_location_of(id)};
        if (target < span.start || span.end <= target) { continue; }
        // Of two that hold the position, the one inside the other
        if (!innermost || (held.start <= span.start && span.end <= held.end)) {
            innermost = id;
            held      = span;
        }
    }
    return innermost;
}

auto expression_span(const ast::AST& tree, ast::node_id node) -> source_span {
    const auto end{tree.end_location_of(node)};
    const auto written{tree.location_of(node)};
    while (true) {
        const auto first{[&]() -> stdx::option<ast::node_id> {
            if (const auto e{tree.get_as_opt<ast::call_expr>(node)}) {
                return ast::node_id{e->function};
            }
            if (const auto e{tree.get_as_opt<ast::index_expr>(node)}) {
                return ast::node_id{e->array};
            }
            if (const auto e{tree.get_as_opt<ast::dot_expr>(node)}) {
                return ast::node_id{e->object};
            }
            if (const auto e{tree.get_as_opt<ast::binary_expr>(node)}) {
                return ast::node_id{e->lhs};
            }
            if (const auto e{tree.get_as_opt<ast::assignment_expr>(node)}) {
                return ast::node_id{e->lhs};
            }
            if (const auto e{tree.get_as_opt<ast::unwrap_expr>(node)}) {
                return ast::node_id{e->operand};
            }
            if (const auto e{tree.get_as_opt<ast::with_expr>(node)}) {
                return ast::node_id{e->base};
            }
            if (const auto e{tree.get_as_opt<ast::initializer_expr>(node)}) {
                return e->object_type.transform(
                    [](ast::expr_handle typed) { return ast::node_id{typed}; });
            }
            if (const auto e{tree.get_as_opt<ast::range_expr>(node)}) {
                return e->lhs.transform([](ast::expr_handle low) { return ast::node_id{low}; });
            }
            return stdx::none;
        }()};
        if (!first) { break; }
        node = *first;
    }
    return {std::min(tree.location_of(node), written), end};
}

auto type_of(const mod::module_t& module, const sema::index::occurrence& name)
    -> stdx::option<types::type&> {
    return name.written.visit([&](auto id) { return module.get_sema_type_opt(id); });
}

auto spelling_of(const mod::module_t& module, const sema::index::occurrence& name)
    -> std::string_view {
    // A name sits on one line, so its text is as long as its columns are apart
    return stdx::string::substr(std::string_view{module.source},
                                module.source.offset_of(name.span.start),
                                name.span.end.column - name.span.start.column);
}

} // namespace ghoti::lsp
