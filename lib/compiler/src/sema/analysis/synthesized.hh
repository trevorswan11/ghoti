#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/type.hh"
#include "compiler/types/valid_range.hh"
#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

class synthesized {
  public:
    explicit synthesized(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_merge_enums(inst_id inst) -> result<operand>;
    // `@Enum(desc)`, one enum per call site and descriptor
    [[nodiscard]] auto builtin_enum(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@Struct(desc)` and `@Union(desc)`, one type per call site and descriptor
    [[nodiscard]] auto builtin_struct(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_union(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@Tuple(types)`, the tuple of the listed element types
    [[nodiscard]] auto builtin_tuple(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A field of a compile-time aggregate, none when it isn't known
    [[nodiscard]] auto known_field(ip::index object, std::string_view name, const source& src)
        -> result<stdx::option<ip::index>>;
    // An enum value as the enum merged from it, its tag rewritten where the merge moved it
    [[nodiscard]] auto widen_enum(const operand& op, types::type& target, const source& src)
        -> result<operand>;
    // Whether `type` is `builtin.AnyError`, which every error enum converts to implicitly
    [[nodiscard]] auto is_any_error(const types::type& type) -> bool;
    // An enum value as an `AnyError`, built by `builtin.__ghoti_any_error`
    [[nodiscard]] auto to_any_error(const operand& op, const source& src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    // The tuple a `@Struct` descriptor with `is_tuple` names
    [[nodiscard]] auto built_tuple(gsl::span<const synthetic_field> fields,
                                   bool                             is_extern,
                                   bool                             is_packed,
                                   const source&                    src) -> result<operand>;
    // The anonymous struct a `@Struct` descriptor with `is_anonymous` names
    [[nodiscard]] auto built_anonymous(gsl::span<const synthetic_field> fields,
                                       bool                             has_layout,
                                       const source&                    src) -> result<operand>;
    // The fields a `StructInfo` or `UnionInfo` lists
    [[nodiscard]] auto descriptor_fields(ip::index        desc,
                                         std::string_view builtin_name,
                                         bool             is_struct,
                                         const source& src) -> result<std::vector<synthetic_field>>;
    // Reads each field's `excludes` from a `@Struct` descriptor into `fields`
    [[nodiscard]] auto descriptor_excludes(ip::index                     desc,
                                           std::vector<synthetic_field>& fields,
                                           bool                          plain_layout,
                                           const source&                 src) -> result<void>;

  private:
    analyzer& a_;
};

namespace comp {

class synthesized {
  public:
    explicit synthesized(compilation& c) noexcept : c_{c} {}

    // The values the backing integer of an enum with `n`'s variants may hold
    [[nodiscard]] auto
    enum_valid_range(const nominal& n, types::type& underlying, bool non_exhaustive) const
        -> stdx::option<types::valid_range>;
    // `n`'s variant values as the type keeps them, for what reads it without the analysis
    [[nodiscard]] auto enum_variant_values(const nominal& n) -> gsl::span<const u128>;
    // An enum with no declaration in any AST, its variants given here
    auto synthesize_enum(nominal&                                     n,
                         gsl::span<const std::string>                 names,
                         std::vector<big_int>                         values,
                         types::type&                                 underlying,
                         bool                                         non_exhaustive,
                         gsl::span<const gsl::not_null<types::type*>> merged_from) -> void;
    auto synthesize_struct(nominal&                         n,
                           gsl::span<const synthetic_field> fields,
                           bool                             is_extern,
                           bool                             is_packed) -> void;
    auto synthesize_union(nominal&                         n,
                          gsl::span<const synthetic_field> fields,
                          synthetic_union                  shape) -> void;
    // `A || B`, one enum per pair of enums however many merges name it
    [[nodiscard]] auto merged_enum(const merge_key& key) -> stdx::option<types::type&>;
    auto               remember_merge(const merge_key& key, types::type& merged) -> void;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
