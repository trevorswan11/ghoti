#pragma once

#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/id.hh"
#include "module/module.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class lsp_index {
  public:
    explicit lsp_index(analyzer& a) noexcept : a_{a} {}

    auto note_type(inst_id inst, const operand& value) -> void;
    auto note_type_at(const source& src, const operand& value) -> void;
    auto note_resolved_member(const source& src, const operand& member) -> void;
    auto note_member_decl(const source& src, const unit& owner, decl_id decl) -> void;
    // The declaration of the method `fn` is an instance of, named at `src`
    auto note_method(const source& src, const instance& fn) -> void;
    auto note_method(const source& src, const unit& owner, inst_id func, decl_id decl) -> void;
    // The interface method whose signature is `func`, named at `src`
    auto note_interface_method(const source& src, const unit& owner, inst_id func) -> void;
    // What the constant `decl` declares evaluated to, when it's a value hover can show
    auto note_value(ast::node_id decl, const operand& value) -> void;
    // Types the `.name` at `at` as what its use expects, which is what completion offers there
    auto note_expected(const source& at, types::type& expected) -> void;
    // The same for each `.name` among a call's `args`, for a call that goes no further
    auto note_expected_arguments(gsl::span<const gsl::not_null<types::type*>> params,
                                 gsl::span<const ref>                         args) -> void;
    auto note_field(const source& src, types::type& type, usize index) -> void;
    // Types a destructuring's `pattern` as the module or the type whose names it takes
    auto note_space(const source& pattern, const operand& space) -> void;
    // Marks where a destructuring's `entry` names a member of `space`, a module or a type
    auto note_taken_name(const ast::initializer_expr::initializer& entry,
                         std::string_view                          name,
                         const operand&                            space) -> void;
    // The `.name` the initializer `init` gives the field `index` of `type` with
    auto note_init_field(inst_id init, std::string_view name, types::type& type, usize index)
        -> void;
    // A variant of `enum_type` named at `src`
    auto note_variant(const source& src, types::type& enum_type, std::string_view name) -> void;
    // A field's or variant's declared name, found under the cursor with its type
    auto note_declared_name(ast::node_id name, types::type& type) -> void;

  private:
    [[nodiscard]] auto is_typed(const operand& value) -> bool;
    // The type of an expression that isn't a name, which its last instruction gives
    auto note_expression(ast::node_id node, const operand& value) -> void;
    auto note_member(const source&              src,
                     const mod::module_t&       owner,
                     ast::node_id               name,
                     stdx::option<types::type&> type) -> void;
    // Types a name, which the pass over a generic's declared bounds takes from an instance
    auto index_type(ast::node_id name, types::type& type) -> void;
    // Whether this body is one of a generic function's or type constructor's instances
    [[nodiscard]] auto in_instance() const noexcept -> bool;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
