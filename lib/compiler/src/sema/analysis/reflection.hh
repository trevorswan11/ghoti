#pragma once

#include <vector>
#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/sema/side_tables.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/alignment.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/type.hh"
#include "compiler/types/valid_range.hh"

namespace ghoti::sema::analysis {

class reflection {
  public:
    explicit reflection(analyzer& a) noexcept : a_{a} {}

    // The values `valid` leaves out of a field of `type`
    [[nodiscard]] auto excluded_of(const types::valid_range& valid, const types::type& type) const
        -> sema::excluded_values;
    [[nodiscard]] auto builtin_type_info(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The `Option` prelude struct `type_name` declares `field` as, holding `value` or empty
    [[nodiscard]] auto info_option(std::string_view        type_name,
                                   std::string_view        field,
                                   stdx::option<ip::index> value,
                                   const source&           src) -> result<ip::index>;

  private:
    // A field's `excludes` as `@typeInfo` shows it
    [[nodiscard]] auto info_excludes(stdx::option<types::valid_range> valid,
                                     types::type&                     type,
                                     const source&                    src) -> result<ip::index>;
    // A generic's own attributes, an error when one reads its parameters
    [[nodiscard]] auto generic_attributes(generic_fn& g, const source& src)
        -> result<sema::resolved_attributes>;
    [[nodiscard]] auto type_info(types::type&                                   type,
                                 stdx::option<const sema::resolved_attributes&> declared,
                                 const source& src) -> result<ip::index>;
    [[nodiscard]] auto function_info(types::type&                                   type,
                                     stdx::option<const sema::resolved_attributes&> declared,
                                     const source& src) -> result<ip::index>;
    [[nodiscard]] auto enum_info(types::type& type, const source& src) -> result<ip::index>;
    [[nodiscard]] auto struct_info(types::type& type, const source& src) -> result<ip::index>;
    [[nodiscard]] auto union_info(types::type& type, const source& src) -> result<ip::index>;
    // A prelude struct `type_name` with the given fields set
    [[nodiscard]] auto info_struct(std::string_view            type_name,
                                   gsl::span<const info_field> fields,
                                   const source&               src) -> result<ip::index>;
    // `builtin.TypeInfo` with `tag` active, a void payload when none is given
    [[nodiscard]] auto info_union(std::string_view        tag,
                                  stdx::option<ip::index> payload,
                                  const source&           src) -> result<ip::index>;
    [[nodiscard]] auto info_variant(std::string_view enum_name,
                                    std::string_view variant,
                                    const source&    src) -> result<ip::index>;
    [[nodiscard]] auto info_slice(std::string_view       elem_name,
                                  std::vector<ip::index> elements,
                                  const source&          src) -> result<ip::index>;
    [[nodiscard]] auto info_name(std::string_view name) -> ip::index;
    // A `[]type` of `types`
    [[nodiscard]] auto info_types(gsl::span<const gsl::not_null<types::type*>> types) -> ip::index;
    [[nodiscard]] auto info_bool(bool value) -> ip::index;
    [[nodiscard]] auto info_int(u64 value, types::type& type) -> ip::index;
    // An alignment as `Option(usize)`, empty for a type's natural alignment
    [[nodiscard]] auto info_alignment(std::string_view               type_name,
                                      stdx::option<types::alignment> alignment,
                                      const source&                  src) -> result<ip::index>;
    // Field `index`'s default folded at compile time, none when it has none or it doesn't fold
    [[nodiscard]] auto field_default_value(types::type& type, usize index, const source& src)
        -> result<stdx::option<ip::index>>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
