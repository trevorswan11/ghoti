#pragma once

#include <string_view>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

// The edit adding `entry` after a closure literal's last capture, or giving it a clause of its own
[[nodiscard]] auto add_capture_edit(const ast::AST&           tree,
                                    const ast::function_expr& fn,
                                    std::string_view          entry) -> fix_edit;

// The edit turning a `&n` or `&mut n` capture into the copy `n`
[[nodiscard]] auto copy_capture_edit(const ast::AST& tree, const ast::closure_capture& capture)
    -> fix_edit;

} // namespace ghoti::sema
