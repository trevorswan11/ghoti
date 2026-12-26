#pragma once

#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/alignment.hh"
#include "types/type.hh"
#include "support/big_int.hh"

namespace ghoti::sema::analysis {

constexpr std::string_view EXTERN_FN_AUTO{"`.auto` is ghoti's own calling convention, which "
                                          "`fn(...)` already has; `extern fn(...)` is for "
                                          "the ones C uses"};

class type_checks {
  public:
    explicit type_checks(analyzer& a) noexcept : a_{a} {}

    // Reports a `Ctor(auto)` pattern in a type that stores a value, behind views or not
    [[nodiscard]] auto reject_pattern(const types::type& type, const source& src) -> result<void>;
    // Reports a `let` of a type whose values hold `type`s, which only exist at compile time
    [[nodiscard]] auto reject_type_holding(const types::type& type, const source& src)
        -> result<void>;
    // Reports a C boundary passing an aggregate by value on a target with no C ABI model
    [[nodiscard]] auto check_c_abi_model(const types::type& fn_type, const source& src)
        -> result<void>;
    // Reports an `extern` declaration's type carrying a number C has no type for
    [[nodiscard]] auto check_extern_scalars(const types::type& type, const source& src)
        -> result<void>;
    [[nodiscard]] auto check_extern_field(const types::type& type,
                                          std::string_view   kind,
                                          std::string_view   name,
                                          const source&      src) -> result<void>;
    // Reports an interface or bare `dyn`, which no storage can hold by value
    [[nodiscard]] auto check_storable(const types::type& type, const source& src) -> result<void>;
    // Reports a type no function or requirement can take as a parameter, or give back
    [[nodiscard]] auto check_param(const types::type& type, const source& src) -> result<void>;
    [[nodiscard]] auto check_return(const types::type& type, const source& src) -> result<void>;
    // Reports storage of `noreturn`, which has no values, also as an array's elements
    [[nodiscard]] auto check_inhabited(const types::type& type, const source& src) -> result<void>;
    // Reports `mut?` outside a function's parameters, result, and locals
    [[nodiscard]] auto check_unpolymorphic(const types::type& type, const source& src)
        -> result<void>;
    // Reports an `opaque` where a size is needed, `use` finishing "so it can't be ..."
    [[nodiscard]] auto check_sized(const types::type& type, std::string_view use, const source& src)
        -> result<void>;
    // Reports an `opaque` passed or returned by value
    [[nodiscard]] auto check_passable(const types::type& type, const source& src) -> result<void>;
    // Reports a vector in an `extern` type that has no C ABI
    [[nodiscard]] auto check_extern_type(const types::type& type, const source& src)
        -> result<void>;
    [[nodiscard]] auto analyze_int_value(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_int_lit(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_float_lit(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_int_type(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_func(inst_id inst) -> result<operand>;
    // `^T`, `&T` and `[]T`
    [[nodiscard]] auto analyze_elem_type(inst_id inst, tag t) -> result<operand>;
    [[nodiscard]] auto analyze_array_type(inst_id inst) -> result<operand>;
    // Resolves an anonymous element type written in a slice or array, which nothing else resolves
    auto resolve_anonymous_element(types::type& elem, const source& src) -> result<void>;
    [[nodiscard]] auto analyze_fn_type(inst_id inst) -> result<operand>;
    // `struct { T0, T1 }`, a pack spread as its last element giving one element per pack value
    [[nodiscard]] auto analyze_tuple_type(inst_id inst) -> result<operand>;
    // The tuple of `elements`, each checked as a field is
    [[nodiscard]] auto tuple_type(gsl::span<const gsl::not_null<types::type*>> elements,
                                  bool                                         is_extern,
                                  const source& src) -> result<gsl::not_null<types::type*>>;
    // The anonymous struct of `fields` named `names`, each checked as a field is
    [[nodiscard]] auto anonymous_struct_type(gsl::span<const std::string_view>            names,
                                             gsl::span<const gsl::not_null<types::type*>> fields,
                                             const source&                                src)
        -> result<gsl::not_null<types::type*>>;
    // Whether `type` holds by value, through arrays and tuples, a type resolving its own fields
    [[nodiscard]] auto holds_resolving(const types::type& type) -> bool;
    // Resolves the fields of what `type` holds by value, through arrays and tuples
    [[nodiscard]] auto require_held_fields(types::type& type, const source& src) -> result<void>;
    [[nodiscard]] auto checked_alignment(stdx::option<big_int> value, const source& src)
        -> result<types::alignment>;
    // An array length, which must be known at compile time
    [[nodiscard]] auto array_length(ref len_ref, const source& src) -> result<types::element_count>;
    // The length a known value gives, unknown for one a generic body's check leaves so
    [[nodiscard]] auto length_of(ip::index value) const -> stdx::option<types::element_count>;
    [[nodiscard]] auto check_sentinel_element(const types::type& type, const source& src)
        -> result<void>;

  private:
    using use_site = analyzer::use_site;

  private:
    // Whether the target has x87's native 80-bit float, which C's `long double` maps to
    [[nodiscard]] auto native_f80() const -> bool;
    // Whether `r` spells a reference type itself, rather than naming one through a parameter
    [[nodiscard]] auto writes_reference(ref r) const -> bool;
    // Reports a reference as an array or slice element
    [[nodiscard]] auto check_element(const types::type& type, ref written, const source& src)
        -> result<void>;
    // The use, outside every generic, that asked for the instance this analysis is of
    [[nodiscard]] auto asked_for() const -> stdx::option<const instance_use&>;
    [[nodiscard]] auto
    negated_to_fit(inst_id inst, const big_int& value, const types::type& type) const -> bool;
    // A tuple's or anonymous struct's field type as it is stored, `label` naming it in errors
    [[nodiscard]] auto
    structural_field(types::type& type, std::string_view label, bool is_extern, const source& src)
        -> result<gsl::not_null<types::type*>>;
    // An `align(n)`'s `n`, a power of two known at compile time
    [[nodiscard]] auto alignment_of(ref value_ref, const source& src) -> result<types::alignment>;
    // Whether all zero bits are a value of `type`, as a sentinel needs
    [[nodiscard]] auto zero_is_value(const types::type& type) -> bool;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
