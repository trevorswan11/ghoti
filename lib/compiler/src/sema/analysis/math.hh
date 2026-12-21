#pragma once

#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/float_math.hh"

namespace ghoti::sema::analysis {

class math {
  public:
    using mem_view = analyzer::mem_view;

    explicit math(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_mem_view(inst_id inst) -> result<operand>;
    // A buffer taken apart into its data, element count and, for a destination, byte count
    [[nodiscard]] auto buffer_view(ref arg_ref, const operand& given, u32 role, const source& src)
        -> result<mem_view>;
    // `@memcpy`, `@memmove` and `@memset`
    [[nodiscard]] auto builtin_mem(syntax::builtin_t    which,
                                   gsl::span<const ref> args,
                                   const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_bit_count(syntax::builtin_t    which,
                                         gsl::span<const ref> args,
                                         const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_abs(gsl::span<const ref> args, const source& src) -> result<operand>;
    [[nodiscard]] auto builtin_mul_add(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@addWithOverflow` and the others, a tuple of the wrapped result and whether it overflowed
    [[nodiscard]] auto builtin_overflow(syntax::builtin_t    which,
                                        gsl::span<const ref> args,
                                        const source&        src) -> result<operand>;
    // `@min`, `@max` and the division builtins, whose operands meet at their peer type
    [[nodiscard]] auto builtin_binary_math(syntax::builtin_t    which,
                                           gsl::span<const ref> args,
                                           const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_float_math(syntax::builtin_t    which,
                                          gsl::span<const ref> args,
                                          const source&        src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    [[nodiscard]] auto byte_count(const gir::value& count, usize elem_bytes) -> gir::value;
    // The `.{ result, overflowed }` of known operands, none unless both are known
    [[nodiscard]] auto fold_overflow(syntax::builtin_t which,
                                     const operand&    lhs,
                                     const operand&    rhs,
                                     types::type&      wrapped,
                                     const source&     src) -> result<stdx::option<operand>>;
    // The scalar forms of the math builtins, on operands already analyzed
    [[nodiscard]] auto bit_count_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    // `@byteSwap` and `@bitReverse`, which keep the operand's type
    [[nodiscard]] auto reverse_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    [[nodiscard]] auto abs_of(const operand& arg, const source& src) -> result<operand>;
    [[nodiscard]] auto binary_math_of(syntax::builtin_t which,
                                      const operand&    lhs,
                                      const operand&    rhs,
                                      const source&     src) -> result<operand>;
    [[nodiscard]] auto untyped_division(syntax::builtin_t which,
                                        const big_int&    lhs,
                                        const big_int&    rhs,
                                        types::type&      type,
                                        const source&     src) -> result<operand>;
    [[nodiscard]] auto float_math_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    // `function(x)` in `type`'s format: exact where IEEE rounds it, else compiler_rt's kernel run
    // at compile time, so the fold is what the call computes at runtime. `comptime_float` is f128
    [[nodiscard]] auto
    fold_math(math_function function, f128 x, types::type& type, const source& src) -> result<f128>;
    [[nodiscard]] auto mul_add_of(types::type&             type,
                                  gsl::span<const operand> values,
                                  const source&            src) -> result<operand>;
    // One lane of a math builtin applied to a vector
    [[nodiscard]] auto math_lane(syntax::builtin_t        which,
                                 gsl::span<const operand> lanes,
                                 types::type&             lane,
                                 const source&            src) -> result<operand>;
    // A math builtin applied lane by lane, `declared` naming `@mulAdd`'s type
    [[nodiscard]] auto vector_math(syntax::builtin_t          which,
                                   std::vector<operand>       values,
                                   stdx::option<types::type&> declared,
                                   const source&              src) -> result<operand>;
    // The one byte every byte of a known scalar is, which a `@memset` may fill with
    [[nodiscard]] auto fill_byte(ip::index value, const types::type& elem, const source& src)
        -> result<stdx::option<u8>>;
    // Stores `value` into each element of a `@memset` destination
    [[nodiscard]] auto fill_each(const mem_view& dest, types::type& elem, const gir::value& value)
        -> result<void>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
