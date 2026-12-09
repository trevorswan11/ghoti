#include "driver/cmd/lsp/position_index.hh"

#include <string_view>

#include <stdx/option.hh>
#include <stdx/string.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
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

auto type_of(const mod::module_t& module, const sema::index::occurrence& name)
    -> stdx::option<sema::type&> {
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
