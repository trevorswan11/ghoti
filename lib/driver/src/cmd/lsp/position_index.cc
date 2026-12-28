#include "driver/cmd/lsp/position_index.hh"

#include <algorithm>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"
#include "types/type.hh"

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
