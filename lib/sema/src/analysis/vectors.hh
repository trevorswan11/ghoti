#pragma once

#include <string>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "syntax/builtins.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class vectors {
  public:
    explicit vectors(analyzer& a) noexcept : a_{a} {}

    // The vector a value of `type` reads as, directly or through a reference
    [[nodiscard]] static auto vector_read(types::type& type) -> stdx::option<types::type&>;
    // A known vector's lanes, none when it isn't known
    [[nodiscard]] auto lanes_of(const operand& op, const types::element_count& len)
        -> stdx::option<std::vector<ip::index>>;
    // `@splat` into an array, every element a copy of `scalar`
    [[nodiscard]] auto splat_array(const operand& scalar, types::type& array, const source& src)
        -> result<operand>;
    // Stores the zero that ends a `[n:0]T`, past the elements it counts
    auto end_array(gir::local_id slot, types::type& array) -> void;
    // Stores `fill` into every element of the array at `slot` with a runtime loop
    auto fill_array(gir::local_id slot, types::type& array, const gir::value& fill) -> void;
    // `scalar` in every lane of `vector`
    [[nodiscard]] auto splat(const operand& scalar, types::type& vector, const source& src)
        -> result<operand>;
    // An operand of a lane operator, a scalar taking every lane
    [[nodiscard]] auto vector_operand(const operand&              op,
                                      types::type&                lane,
                                      const types::element_count& len,
                                      const source&               src) -> result<operand>;
    // A lane operand at runtime, where a known scalar is splat rather than built lane by lane
    [[nodiscard]] auto runtime_lanes(const operand& given,
                                     const operand& widened,
                                     const source&  src) -> result<gir::value>;
    // A known vector bound at runtime, built where it is bound and still known to lane folds
    [[nodiscard]] auto bind_known_vector(ip::index known, const source& src) -> result<operand>;
    // Records that a value built at runtime is known, for vector folds
    auto remember_built(const gir::value& built, ip::index known) -> void;
    // A conversion into or out of a vector, none when the types don't pair up
    [[nodiscard]] auto coerce_vector(const operand&     op,
                                     const types::type& from,
                                     types::type&       target,
                                     const source&      src) -> result<stdx::option<operand>>;
    // An operator applied lane by lane
    [[nodiscard]] auto vector_binary(const binary_info& info,
                                     const operand&     lhs,
                                     const operand&     rhs,
                                     const source&      src) -> result<operand>;
    // A read of the lane `index_ref` names
    [[nodiscard]] auto vector_lane(const operand& vector, ref index_ref, const source& src)
        -> result<operand>;
    // A unary operator applied lane by lane
    [[nodiscard]] auto vector_unary(tag t, const operand& value, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_reduce(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_select(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_shuffle(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@vectorLookup(table, indices)`: lane `i` is `table[indices[i]]`, or 0 past the table's end
    [[nodiscard]] auto builtin_vector_lookup(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@maskedLoad`, `@maskedStore`, `@gather` and `@scatter`, which touch only the masked lanes
    [[nodiscard]] auto builtin_masked(syntax::builtin_t    which,
                                      gsl::span<const ref> args,
                                      const source&        src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    // `@maskedLoad` from compile-time memory, lane by lane
    [[nodiscard]] auto masked_load_comptime(gsl::span<const operand> given,
                                            types::type&             lane,
                                            const source&            src) -> result<operand>;
    // A lane builtin's diagnostic, named for the builtin
    [[nodiscard]] auto lane_error(syntax::builtin_t which, std::string message, const source& src)
        -> stdx::err<stop>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
