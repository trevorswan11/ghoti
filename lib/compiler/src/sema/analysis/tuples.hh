#pragma once

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class tuples {
  public:
    using subscript_range = analyzer::subscript_range;

    explicit tuples(analyzer& a) noexcept : a_{a} {}

    // The object of a member access or subscript, an untyped `.{ a, b }` as the tuple it makes
    [[nodiscard]] auto resolve_object(ref object_ref, const source& src) -> result<operand>;
    // The tuple `object` is, directly or through a reference
    [[nodiscard]] auto indexed_tuple(const operand& object)
        -> stdx::option<const sema::types::struct_t&>;
    // A tuple's compile-time index, which names one of its elements
    [[nodiscard]] auto
    tuple_index(const sema::types::struct_t& tuple, ref at_ref, const source& src) -> result<usize>;
    // `t[a..b]`, the tuple of the elements its compile-time bounds select
    [[nodiscard]] auto tuple_slice(const sema::types::struct_t& tuple,
                                   ref                          object_ref,
                                   subscript_range              range,
                                   const source&                src) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
