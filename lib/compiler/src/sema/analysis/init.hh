#pragma once

#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"

namespace ghoti::sema::analysis {

class initializers {
  public:
    using literal_parts = analyzer::literal_parts;

    explicit initializers(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_init_struct(inst_id inst) -> result<operand>;
    // `base with .{ ... }`: a copy of the struct `base` with the listed fields replaced
    [[nodiscard]] auto analyze_with_init(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_init_array(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_array_lit(inst_id inst) -> result<operand>;
    // The initializer `inst` builds as a `type`
    [[nodiscard]] auto init_as(inst_id inst, types::type& type, const source& src)
        -> result<operand>;
    // The values a positional initializer lists, each `x...` entry as the values it spreads
    [[nodiscard]] auto positional_operands(inst_id inst, const source& src)
        -> result<std::vector<operand>>;
    // The values `x...` spreads: a pack's, or a tuple's elements
    [[nodiscard]] auto spread_values(ref spread_ref, const source& src)
        -> result<std::vector<operand>>;
    // A pack named as a value, the tuple of its values
    [[nodiscard]] auto pack_tuple(pack_ref pack, const source& src) -> result<operand>;
    // The type of the tuple a pack named as a value is
    [[nodiscard]] auto pack_tuple_type(pack_ref pack, const source& src)
        -> result<gsl::not_null<types::type*>>;
    // A tuple or anonymous struct of `values`, each converted to its field's type
    [[nodiscard]] auto build_fields(types::type&             type,
                                    gsl::span<const operand> values,
                                    const source&            src) -> result<operand>;
    // The type an untyped `.{ ... }` has: a tuple, or an anonymous struct when it names its fields
    [[nodiscard]] auto literal_type(inst_id inst, const source& src)
        -> result<gsl::not_null<types::type*>>;
    [[nodiscard]] auto literal_type(const literal_parts& parts, const source& src)
        -> result<gsl::not_null<types::type*>>;
    // An untyped `.{ ... }` as the value of that type
    [[nodiscard]] auto aggregate_literal(inst_id inst, const source& src) -> result<operand>;
    // A union whose `index` field holds `given`
    [[nodiscard]] auto
    union_of(types::type& type, usize index, const operand& given, const source& src)
        -> result<operand>;
    // Each field's default, none for a field without one
    [[nodiscard]] auto field_defaults(types::type& type) -> result<std::vector<default_source>>;
    [[nodiscard]] auto
    field_default(types::type& type, usize index, const default_source& from, const source& src)
        -> result<operand>;
    // An element of a folded aggregate as the value its `slot` holds
    [[nodiscard]] auto materialized_element(ip::index element, types::type& slot, const source& src)
        -> result<gir::value>;
    [[nodiscard]] auto materialize_slice(const ip::aggregate_value& agg,
                                         types::type&               type,
                                         const source&              src) -> result<gir::value>;

  private:
    using captured = analyzer::captured;
    using use_site = analyzer::use_site;

  private:
    [[nodiscard]] auto init_struct(inst_id inst, types::type& type, const source& src)
        -> result<operand>;
    // A tuple from the values a positional `.{ a, b }` or `T{ a, b }` lists
    [[nodiscard]] auto init_tuple(inst_id inst, types::type& type, const source& src)
        -> result<operand>;
    // The values a positional initializer lists, none for one that names fields
    [[nodiscard]] auto positional_values(inst_id inst) -> stdx::option<gsl::span<const ref>>;
    [[nodiscard]] auto literal_parts_of(inst_id inst, const source& src) -> result<literal_parts>;
    [[nodiscard]] auto init_union(inst_id inst, types::type& type, const source& src)
        -> result<operand>;
    [[nodiscard]] auto init_array(inst_id inst, types::type& type, const source& src)
        -> result<operand>;
    [[nodiscard]] auto evaluate_field_default(types::type&          type,
                                              usize                 index,
                                              const default_source& from,
                                              const source&         src) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
