#include "compiler/sema/fixes.hh"

#include <string>
#include <string_view>

#include <fmt/format.h>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

auto add_capture_edit(const ast::AST& tree, const ast::function_expr& fn, std::string_view entry)
    -> fix_edit {
    if (!fn.captures.empty()) {
        const auto& last{fn.captures.back()};
        const auto  end{last.init ? tree.end_location_of(ast::node_id{*last.init})
                                  : tree.end_location_of(ast::node_id{last.name})};
        return {.span = source_span::point(end), .replacement = fmt::format(", {}", entry)};
    }
    const auto body{tree.location_of(ast::node_id{*fn.body})};
    return {.span = source_span::point(body), .replacement = fmt::format("|{}| ", entry)};
}

auto copy_capture_edit(const ast::AST& tree, const ast::closure_capture& capture) -> fix_edit {
    // `&` is one column and `&mut ` five
    const auto  name_at{tree.location_of(ast::node_id{capture.name})};
    const usize prefix{capture.how == ast::closure_capture::mode::SHARED       ? 1U
                       : capture.how == ast::closure_capture::mode::SHARED_MUT ? 5U
                                                                               : 0U};
    return {
        .span        = {{name_at.line, name_at.column - prefix},
                        tree.end_location_of(ast::node_id{capture.name})},
        .replacement = std::string{tree.get_as<ast::identifier_expr>(capture.name).name},
    };
}

} // namespace ghoti::sema
