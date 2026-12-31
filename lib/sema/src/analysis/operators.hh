#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Operators a program's own types define through `builtin`'s `Add`, `Neg` and the rest
class operators {

  public:
    explicit operators(analyzer& a) noexcept : a_{a} {}

    // Whether `iface` is behind an operator, a compound assignment included
    [[nodiscard]] static auto is_operator(compilation& c, const types::type& iface) -> bool;

    // `lhs op rhs` where a side's type is a program's own, none when both are the language's
    [[nodiscard]] auto
    binary(inst_id inst, tag t, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // `op value` where the value's type is a program's own, none when it is the language's
    [[nodiscard]] auto unary(inst_id inst, tag t, const operand& value, const source& src)
        -> result<stdx::option<operand>>;

    // `lhs op rhs` or `op lhs` as the bounds of the body being checked promise, none if none does
    [[nodiscard]] auto promised(inst_id                      inst,
                                tag                          t,
                                const operand&               lhs,
                                stdx::option<const operand&> rhs,
                                const source&                src) -> result<stdx::option<operand>>;
    // The bound `lhs op rhs` or `op lhs` needs, as a `where` clause writes it
    [[nodiscard]] auto bound_needed(tag t, types::type& lhs, stdx::option<types::type&> rhs) const
        -> std::string;
    // What the compound assignment whose operator `inst` is assigns to, none for any other operator
    [[nodiscard]] auto target_of(inst_id inst) const -> stdx::option<ref>;

  private:
    using use_site = analyzer::use_site;

    // The interface behind an operator, and its one method
    struct backing {
        std::string_view iface;
        std::string_view method;
        // The interface and method of its compound assignment, empty for a unary one
        std::string_view assign_iface{};
        std::string_view assign_method{};

        [[nodiscard]] auto is_unary() const noexcept -> bool { return assign_iface.empty(); }
        // What backs `a += b` where `a` is changed in place
        [[nodiscard]] auto assigning() const noexcept -> backing {
            return {.iface         = assign_iface,
                    .method        = assign_method,
                    .assign_iface  = assign_iface,
                    .assign_method = assign_method};
        }
    };

    // One side of an operator, and the instruction that gave it unless it was converted since
    struct side {
        operand           value;
        stdx::option<ref> written{};
    };

    // Whether two places are in the same memory
    enum class overlaps : u8 {
        NEVER,
        MAYBE,
        ALWAYS,
    };

    // An impl to call, and the type each side it takes is given as
    struct chosen {
        gsl::not_null<impl_instance*> applied;
        gsl::not_null<types::type*>   lhs;
        gsl::not_null<types::type*>   rhs;
    };

  private:
    [[nodiscard]] static auto backing_of(tag t) noexcept -> stdx::option<backing>;
    // The plain operator whose wrapping or saturating form `t` is, else `t`
    [[nodiscard]] static auto plain_of(tag t) noexcept -> tag;

    // Whether a side takes its type from the other one
    [[nodiscard]] auto awaits_type(const operand& value) const -> bool;
    // `iface(rhs)`, or `iface` itself when `rhs` is none
    [[nodiscard]] auto interface_for(std::string_view           iface,
                                     stdx::option<types::type&> rhs,
                                     const source& src) -> result<gsl::not_null<types::type*>>;
    // What each impl of the operator for `lhs` takes on its right
    [[nodiscard]] auto rights_of(types::type& lhs, const backing& by, const source& src)
        -> result<std::vector<gsl::not_null<types::type*>>>;
    // `a += b` by an impl that changes `a` where it is, none when no impl does
    [[nodiscard]] auto assign(inst_id        inst,
                              tag            t,
                              const backing& by,
                              const operand& lhs,
                              const operand& rhs,
                              const source&  src) -> result<stdx::option<operand>>;
    // Reports an `a += b` whose `a + b` can't go back into `a`
    [[nodiscard]] auto
    check_assigned(tag t, const backing& by, const chosen& found, const source& src)
        -> result<void>;
    // Whether changing `a` in place may change what `b` reads
    [[nodiscard]] auto overlap_of(ref a, ref b) const -> overlaps;
    // The operator as `inst` writes it, with the `=` of a compound assignment
    [[nodiscard]] auto spelled(inst_id inst, tag t) const -> std::string;
    // `promised`, by the bounds that `by` backs
    [[nodiscard]] auto promised_by(inst_id                      inst,
                                   tag                          t,
                                   const backing&               by,
                                   const operand&               lhs,
                                   stdx::option<const operand&> rhs,
                                   const source& src) -> result<stdx::option<operand>>;
    // Whether `iface` is made by the interface constructor `ctor`, or is it
    [[nodiscard]] auto backs(const types::type& iface, const backing& by, const source& src)
        -> result<bool>;
    // The type on the right of the binary operator interface `iface`
    [[nodiscard]] auto right_of(const types::type& iface) -> stdx::option<types::type&>;
    // The impl to call, none when there is none
    [[nodiscard]] auto
    choose(tag t, const backing& by, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<chosen>>;
    // The one of `among` that `value` fits best, none when none does, and an error when several do
    [[nodiscard]] auto pick(tag                                             t,
                            const operand&                                  value,
                            const std::vector<gsl::not_null<types::type*>>& among,
                            const source& src) -> result<stdx::option<types::type&>>;
    // Calls `method` of an impl as the operator `inst`
    [[nodiscard]] auto call(inst_id              inst,
                            impl_instance&       applied,
                            std::string_view     method,
                            std::vector<operand> args,
                            const source&        src) -> result<operand>;
    // `given` as a `&type`, borrowed where it lives when it is one already
    [[nodiscard]] auto lend(const side& given, types::type& type, const source& src)
        -> result<operand>;
    // Reports that no impl takes these sides, saying what would
    [[nodiscard]] auto report_missing(inst_id        inst,
                                      tag            t,
                                      const backing& by,
                                      const operand& lhs,
                                      const operand& rhs,
                                      const source&  src) -> result<stdx::option<operand>>;
    [[nodiscard]] auto
    missing_note(const backing& by, const operand& lhs, const operand& rhs, const source& src)
        -> result<std::string>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
