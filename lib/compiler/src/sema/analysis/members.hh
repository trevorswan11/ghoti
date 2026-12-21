#pragma once

#include <string>

#include <stdx/option.hh>

#include "compiler/ast/id.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/type.hh"

namespace ghoti::sema::analysis {

namespace comp {

class members {
  public:
    explicit members(compilation& c) noexcept : c_{c} {}

    // What a function declared in `n`'s namespace sees of it
    [[nodiscard]] auto member_context_of(nominal& n) -> member_context;
    // A method's `self` type for its modifier, none for a modifier Sema doesn't implement yet
    [[nodiscard]] auto self_param_type(const member_context&        member,
                                       ast::type_modifier::modifier how)
        -> stdx::option<types::type&>;
    // A function's symbol, under its ctor instance's prefix when it has one
    [[nodiscard]] auto
    member_symbol(const unit& u, decl_id decl, inst_id func, const member_context& member)
        -> result<std::string>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
