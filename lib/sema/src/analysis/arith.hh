#pragma once

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "gir/instruction.hh"
#include "gir/semantics.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/float128.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class arith {
  public:
    explicit arith(analyzer& a) noexcept : a_{a} {}

    // A known operand's unary result, none when it doesn't fold
    [[nodiscard]] auto fold_unary(tag t, const operand& value, types::type& type)
        -> stdx::option<operand>;
    [[nodiscard]] auto analyze_binary(inst_id inst, tag t) -> result<operand>;
    // The binary operator later in `body` whose left side is `call`, read through its reference
    [[nodiscard]] auto reading_binary(gsl::span<const inst_id> body, inst_id call) const
        -> stdx::option<inst_id>;
    [[nodiscard]] auto analyze_unary(inst_id inst, tag t) -> result<operand>;
    // `++`/`--`'s value, which must be an integer
    [[nodiscard]] auto analyze_int_only(inst_id inst) -> result<operand>;
    // A unary operator of an inferred cast, once the type it is used as is known
    [[nodiscard]] auto unary_as(inst_id inst, types::type& target, const source& src)
        -> result<operand>;
    [[nodiscard]] auto analyze_bool_op(inst_id inst, bool is_and) -> result<operand>;
    // `lhs op rhs` when both are known and the operation doesn't fault, else none
    // `r` computed again in the wider `target`, when it has an untyped side
    [[nodiscard]] auto widened_arithmetic(ref r, types::type& target, const source& src)
        -> result<stdx::option<gir::value>>;
    [[nodiscard]] auto fold_binary(const binary_info& info,
                                   types::type&       peer,
                                   const operand&     lhs,
                                   const operand&     rhs,
                                   const source&      src) -> result<stdx::option<operand>>;
    [[nodiscard]] auto fold_float(const binary_info& info, types::type& peer, f128 lhs, f128 rhs)
        -> stdx::option<operand>;
    // Whether `gir::semantics` folds `t`'s values, which it does up to 128 bits
    [[nodiscard]] static auto folds_exactly(const types::type& t) -> bool;
    // Whether the runtime instruction for `op` on `t` checks for overflow
    [[nodiscard]] auto checks_overflow(gir::semantics::int_op op, const types::type& t) const
        -> bool;
    // Makes the result slots of the `and` / `or` ops whose left side starts at `inst`
    auto start_bool_ops(inst_id inst) -> void;
    // A binary operator of an inferred cast and an untyped value, once its type is known
    [[nodiscard]] auto binary_as(inst_id inst, types::type& target, const source& src)
        -> result<operand>;
    // What stepping `count` items of `item` leaves of `had`, none for the item's own alignment
    [[nodiscard]] auto stepped_alignment(stdx::option<types::alignment> had,
                                         types::type&                   item,
                                         const operand&                 count,
                                         const source&                  src)
        -> result<stdx::option<types::alignment>>;
    // `p + n`'s type, keeping only the alignment the step leaves `p`'s address
    [[nodiscard]] auto stepped_pointer(types::type&   ptr_type,
                                       const operand& count,
                                       const source&  src) -> result<gsl::not_null<types::type*>>;

  private:
    using merge_op = analyzer::merge_op;
    using use_site = analyzer::use_site;

  private:
    // The values a range counter takes, when its loop's bounds are known
    [[nodiscard]] auto counter_range(ref r, const operand& op) const -> stdx::option<value_range>;

    // `+`, `-` or `*` of a range capture and an untyped constant, which keeps a range of its own
    [[nodiscard]] auto ranged_arithmetic(inst_id            inst,
                                         const binary_info& info,
                                         const operand&     lhs,
                                         const operand&     rhs,
                                         const source&      src) -> result<stdx::option<operand>>;
    // A reference's referent, read at compile time or at runtime, and any other operand as is
    [[nodiscard]] auto read_reference(const operand& op, const source& src) -> result<operand>;
    [[nodiscard]] auto unary_of(inst_id inst, tag t, const operand& operand_value)
        -> result<operand>;
    [[nodiscard]] auto
    analyze_shift(inst_id inst, const binary_info& info, const operand& lhs, const operand& rhs)
        -> result<operand>;
    [[nodiscard]] auto
    fold_shift(const binary_info& info, const operand& lhs, const operand& rhs, const source& src)
        -> result<operand>;
    // `u == .field` on a tagged union, none for any other comparison
    [[nodiscard]] auto
    compare_tag(const binary_info& info, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // A comparison of pointers or `nullptr`, none for any other comparison
    [[nodiscard]] auto compare_pointers(const binary_info& info,
                                        const operand&     lhs,
                                        const operand&     rhs,
                                        const source&      src) -> result<stdx::option<operand>>;
    [[nodiscard]] auto fold_into_merge(const binary_info& info,
                                       const operand&     lhs,
                                       const operand&     rhs,
                                       const source&      src) -> result<stdx::option<operand>>;
    // The result slot of a runtime `and` / `or`, holding the value its left side decides alone
    [[nodiscard]] auto bool_slot(inst_id inst, bool is_and) -> gir::value;
    // A comparison of an integer with an untyped number outside its type, known whatever the value
    [[nodiscard]] auto compare_out_of_range(const binary_info& info,
                                            const operand&     lhs,
                                            const operand&     rhs) -> stdx::option<bool>;
    // `+` or a comparison of two known strings, none for anything else
    [[nodiscard]] auto string_binary(const binary_info& info,
                                     const operand&     lhs,
                                     const operand&     rhs) -> stdx::option<ip::index>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
