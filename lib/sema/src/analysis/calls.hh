#pragma once

#include <functional>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <string_view>

#include "bounds.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class calls {
  public:
    using use_site = analyzer::use_site;

    explicit calls(analyzer& a) noexcept : a_{a} {}

    // The defaults that a call with `given` arguments leaves off, none unless each is a literal
    [[nodiscard]] auto literal_defaults(instance& target, usize given)
        -> result<std::vector<operand>>;
    // Runs `call` the way a `@call` modifier asks
    [[nodiscard]] auto with_modifier(stdx::option<ref>                       modifier,
                                     const source&                           src,
                                     const std::function<result<operand>()>& call)
        -> result<operand>;
    // Makes `call` with the modifier `how`
    [[nodiscard]] auto called_as(ast::call_modifier                      how,
                                 const source&                           src,
                                 const std::function<result<operand>()>& call) -> result<operand>;
    // A call's arguments with each `rest...` spread into the pack's values
    [[nodiscard]] auto expanded_args(gsl::span<const ref> args,
                                     gsl::span<const u32> pack_mask,
                                     const source&        src) -> result<std::vector<call_arg>>;
    // The function a reference to one, or the address of a slot holding one, is called as
    [[nodiscard]] auto held_callable(const operand& callee, const source& src)
        -> result<stdx::option<operand>>;
    // The implicit `&arg` of an argument passed for a read-only `&T`
    [[nodiscard]] auto
    borrow_argument(const types::type& param, ref arg, const use_site& site, const source& src)
        -> result<stdx::option<operand>>;
    // Where a runtime read like `xs[i]` or `s.f` reads from, within globals too with `globals`
    [[nodiscard]] auto read_place(ref arg, const source& src, bool globals = false)
        -> result<stdx::option<place>>;
    // A `&type` to a copy of `value` that lives for the call
    [[nodiscard]] auto borrow_copy(const operand& value, types::type& type, const source& src)
        -> result<operand>;
    // Whether `written` reads some bits of a packed struct, or a lane, which nothing can point at
    [[nodiscard]] auto reads_bits(ref written, const source& src) -> result<bool>;
    // A side of an operator as a `&T`, borrowed where it lives when `written` still gives it
    [[nodiscard]] auto borrow_side(const operand&    given,
                                   stdx::option<ref> written,
                                   const source&     src) -> result<operand>;
    // An argument of a call that spreads another, borrowed as any is when it was written itself
    [[nodiscard]] auto argument_beside(const types::type& param,
                                       const call_arg&    arg,
                                       const use_site&    site,
                                       const source&      src) -> result<operand>;
    // An argument a C-variadic function takes after its parameters, passed in its own type
    [[nodiscard]] auto variadic_argument(const operand& given, const source& src)
        -> result<gir::value>;
    // Gives a tracked callee its caller's place, between its `fixed` parameters and any extras
    auto pass_location(std::vector<gir::value>& values, usize fixed, const source& src)
        -> result<void>;
    // The argument `arg`, borrowed when `param` is a `&T` that `borrow_argument` takes it for
    [[nodiscard]] auto
    argument_for(const types::type& param, ref arg, const use_site& site, const source& src)
        -> result<operand>;
    [[nodiscard]] auto analyze_call(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_field_call(inst_id inst) -> result<operand>;
    // Calls a function or generic `callee` evaluated to
    [[nodiscard]] auto call_operand(const operand&       callee,
                                    gsl::span<const ref> args,
                                    const source&        src,
                                    const source&        callee_src) -> result<operand>;
    // A call whose arguments may expand packs, `f(rest...)`
    [[nodiscard]] auto call_expanding(const operand&       callee,
                                      gsl::span<const ref> args,
                                      gsl::span<const u32> pack_mask,
                                      const source&        src,
                                      const source&        callee_src) -> result<operand>;
    // A call of `target` on arguments that match its GIR parameters
    [[nodiscard]] auto
    call_with(instance& target, std::vector<operand> args, const source& src, bool through_member)
        -> result<operand>;

  private:
    [[nodiscard]] auto field_call_unmodified(inst_id              inst,
                                             ref                  object_ref,
                                             std::string_view     name,
                                             gsl::span<const ref> args,
                                             gsl::span<const u32> pack_mask) -> result<operand>;
    // A plain function called with arguments a pack was spread into
    [[nodiscard]] auto call_expanded(instance&             target,
                                     std::vector<call_arg> values,
                                     const source&         src,
                                     const source&         callee_src) -> result<operand>;
    // `T.name(args)`, the function `T` or a bound on it gives
    [[nodiscard]] auto call_type_member(inst_id              inst,
                                        types::type&         owner,
                                        std::string_view     name,
                                        gsl::span<const ref> args,
                                        const source&        src) -> result<operand>;
    // Whether the impl being written has its own `name` for the bounded receiver, its target
    [[nodiscard]] auto named_by_impl(const bounds::bounded_receiver& bounded,
                                     std::string_view                name) const -> bool;
    // `s.f()` where `f` is a field holding a plain function
    [[nodiscard]] auto call_through_field(ref                  object_ref,
                                          std::string_view     name,
                                          gsl::span<const ref> args,
                                          gsl::span<const u32> pack_mask,
                                          const source&        src) -> result<operand>;
    // A call through a function value of type `fn`
    [[nodiscard]] auto call_value(const gir::value&      callee,
                                  const types::function& fn,
                                  gsl::span<const ref>   args,
                                  const source&          src) -> result<operand>;
    // The same with its arguments already resolved, as a spread pack's or tuple's are
    [[nodiscard]] auto call_value(const gir::value&         callee,
                                  const types::function&    fn,
                                  gsl::span<const call_arg> args,
                                  const source&             src) -> result<operand>;
    // Calls one with `give(i, site)` as the value of each argument
    template <typename Give>
    [[nodiscard]] auto call_value_with(const gir::value&      callee,
                                       const types::function& fn,
                                       usize                  count,
                                       const source&          src,
                                       const Give&            give) -> result<operand>;
    [[nodiscard]] auto check_value_arity(const types::function& fn, usize given, const source& src)
        -> result<void>;
    // The call of a function value with its arguments converted
    [[nodiscard]] auto indirect_call(const gir::value&       callee,
                                     const types::function&  fn,
                                     std::vector<gir::value> values) -> operand;
    // Reports a call of `target` given the wrong number of arguments
    auto report_count(const instance& target, usize given, bool hidden, const source& src)
        -> stdx::err<stop>;
    // A call of `target`. `through_member` calls a type's function by its name: `T.f(x)`
    [[nodiscard]] auto call_function(instance&            target,
                                     gsl::span<const ref> args,
                                     const source&        src,
                                     const source&        callee_src,
                                     bool                 through_member) -> result<operand>;

  private:
    analyzer& a_;
};

namespace comp {

class calls {
  public:
    explicit calls(compilation& c) noexcept : c_{c} {}

    // Reports each `@call` modifier its call can't honor
    auto check_call_modifiers() -> void;

  private:
    auto check_call_modifier(const modified_call& site) -> void;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
