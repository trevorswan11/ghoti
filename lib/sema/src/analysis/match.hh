#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/pattern.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class match {
  public:
    using capture_access = analyzer::capture_access;

    explicit match(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_match(inst_id inst) -> result<operand>;
    // The name a capture binds, empty for `|_|`
    [[nodiscard]] auto capture_name(const ast::capture_t& capture) const -> std::string_view;
    // A capture's slot type, a `&v` or `^v` capture's checked against where it's reached
    [[nodiscard]] auto capture_type(const sema::pattern::capture_site& site, capture_access root)
        -> result<gsl::not_null<types::type*>>;
    // A capture's type under its modifier, `what` naming the value in its errors
    [[nodiscard]] auto alias_type(ast::type_modifier modifier,
                                  types::type&       value_type,
                                  capture_access     access,
                                  std::string_view   what,
                                  const source&      src) -> result<gsl::not_null<types::type*>>;

  private:
    using arm_signature  = analyzer::arm_signature;
    using capture_slot   = analyzer::capture_slot;
    using comptime_alias = analyzer::comptime_alias;
    using match_arm      = analyzer::match_arm;
    using match_lowering = analyzer::match_lowering;
    using match_root     = analyzer::match_root;
    using match_subject  = analyzer::match_subject;
    using use_site       = analyzer::use_site;

  private:
    // Reports a subject no pattern can be matched against
    [[nodiscard]] auto check_match_subject(const types::type& type, const source& src)
        -> result<void>;
    // Resolves a value to match and checks it can be matched
    [[nodiscard]] auto match_subject_of(ref operand_ref, bool comptime_match, const source& src)
        -> result<match_subject>;
    // `match (.{ a, b })`, with each value a column of its own
    [[nodiscard]] auto analyze_subjects_match(inst_id                       inst,
                                              std::vector<match_subject>    subjects,
                                              const std::vector<match_arm>& arms,
                                              u32                           match_flags,
                                              stdx::option<u32> catch_all) -> result<operand>;
    // A multi-value arm's pattern, as one child per value it constrains
    [[nodiscard]] auto subjects_pattern(inst_id pat, gsl::span<const match_subject> subjects)
        -> result<sema::pattern::node_ptr>;
    // The names an alternative binds, checked to be bindable
    [[nodiscard]] auto arm_names(const sema::pattern::node& node) -> result<arm_signature>;
    // Reports an arm no path reaches and a value no arm covers
    [[nodiscard]] auto check_decision_tree(const sema::pattern::decision_tree&          tree,
                                           const std::vector<sema::pattern::row_input>& rows,
                                           gsl::span<const inst_id>      row_patterns,
                                           const std::vector<match_arm>& arms,
                                           stdx::option<u32>             catch_all,
                                           u32                           match_flags,
                                           const source&                 src) -> result<void>;
    // Warns when one place is listed twice and a `&mut` capture of it can change the other
    void               warn_aliased_subjects(gsl::span<const match_subject>               subjects,
                                             const std::vector<sema::pattern::row_input>& rows);
    [[nodiscard]] auto match_arms(inst_id inst) -> std::vector<match_arm>;
    // A pattern's value as written, which must be known at compile time
    [[nodiscard]] auto pattern_operand(gsl::span<const inst_id> body, const source& src)
        -> result<operand>;
    // Replaces an `unroll |x|` arm with one arm per value of `type`, the copies after every arm
    [[nodiscard]] auto unroll_arm(std::vector<match_arm>&                            arms,
                                  std::vector<std::vector<sema::pattern::node_ptr>>& patterns,
                                  u32                                                arm,
                                  types::type&                                       type,
                                  const source& src) -> result<void>;
    // A match on a type takes no guard or capture, and needs a catch-all arm
    [[nodiscard]] auto check_type_match(stdx::option<u32> catch_all, const source& src)
        -> result<void>;
    // A pattern's value, which must be known at compile time
    [[nodiscard]] auto pattern_value(gsl::span<const inst_id> body,
                                     types::type&             type,
                                     const source&            src) -> result<ip::index>;
    // A nested pattern, unlike a whole one, must be known at compile time
    [[nodiscard]] auto
    pattern_node(inst_id pat, types::type& type, bool place_is_const = false, bool top_level = true)
        -> result<sema::pattern::node_ptr>;
    // A pattern's value when it is known at compile time, none when it is only known at runtime
    [[nodiscard]] auto known_pattern(gsl::span<const inst_id> body,
                                     types::type&             type,
                                     const source& src) -> result<stdx::option<ip::index>>;
    // A pattern compared whole at runtime, tested in source order
    [[nodiscard]] auto opaque_pattern(inst_id pat, types::type& type, bool top_level)
        -> result<sema::pattern::node_ptr>;
    // `"ab"` against bytes: a slice's length and bytes, or an array's bytes
    [[nodiscard]] auto string_pattern(inst_id pat, ip::index text, types::type& type)
        -> result<sema::pattern::node_ptr>;
    // Whether the known `value` passes an opaque pattern, known at compile time too
    [[nodiscard]] auto known_opaque(const sema::pattern::node& node,
                                    ip::index                  value,
                                    const source&              src) -> result<bool>;
    // Whether `subject` passes the opaque pattern `pat`
    [[nodiscard]] auto opaque_test(const gir::value& subject, inst_id pat) -> result<gir::value>;
    // The `|x|` a `pat_capture` was written as
    [[nodiscard]] auto pattern_capture(inst_id pat) const -> const ast::capture_t&;
    // The module or type `r` is, whose names a destructuring takes, none for any other value
    [[nodiscard]] auto namespace_at(ref r, bool comptime_match, const source& src)
        -> result<stdx::option<operand>>;
    // Checks a destructuring's `pat` of the module or type `space`, whose names its captures read
    [[nodiscard]] auto check_names(inst_id pat, const operand& space) -> result<void>;
    // Checks one that takes the value `held` apart, which has to match whatever that holds
    [[nodiscard]] auto check_irrefutable(inst_id pat, const operand& held) -> result<void>;
    // `.{ ... }` against an array, a struct or a slice
    [[nodiscard]] auto aggregate_pattern(inst_id pat, types::type& type, bool place_is_const)
        -> result<sema::pattern::node_ptr>;
    // `.name(p)` against a tagged union, the payload matched by `p`
    [[nodiscard]] auto variant_pattern(inst_id pat, types::type& type, bool place_is_const)
        -> result<sema::pattern::node_ptr>;
    // The error for a compile-time match that reaches an undefined value
    [[nodiscard]] auto undefined_match(const source& src) -> stdx::err<stop>;
    // Whether the known `value` matches `node`, collecting the values its captures bind
    [[nodiscard]] auto known_match(const sema::pattern::node&                           node,
                                   ip::index                                            value,
                                   std::vector<std::pair<std::string_view, ip::index>>& bound,
                                   const source&                                        src,
                                   const stdx::option<comptime_alias>& at = stdx::none)
        -> result<bool>;
    // Binds each name an arm's patterns capture to what `lookup` gives for it
    template <typename Lookup> void bind_arm_names(const match_arm& arm, Lookup&& lookup);
    // The value of a runtime match that runs entirely at compile time to a number or `bool`
    [[nodiscard]] auto fold_match(inst_id                                      inst,
                                  const std::vector<match_arm>&                arms,
                                  const std::vector<sema::pattern::row_input>& rows,
                                  gsl::span<const ref>                         operand_refs,
                                  const source& src) -> result<stdx::option<operand>>;
    // A compile-time `match` on a type or untyped number, comparing each pattern's value
    [[nodiscard]] auto match_by_value(const std::vector<match_arm>& arms,
                                      stdx::option<u32>             catch_all,
                                      const operand&                scrutinee,
                                      types::type&                  type,
                                      const source&                 src) -> result<operand>;
    // A `match` at compile time, which analyzes only the arm it takes
    [[nodiscard]] auto run_match(inst_id                                       inst,
                                 gsl::span<const ref>                          subjects,
                                 const std::vector<match_arm>&                 arms,
                                 const std::vector<sema::pattern::row_input>&  rows,
                                 gsl::span<const operand>                      scrutinees,
                                 const source&                                 src,
                                 bool                                          binding,
                                 gsl::span<const stdx::option<comptime_alias>> roots)
        -> result<operand>;
    // The arms a subject known at compile time can't reach
    [[nodiscard]] auto arms_ruled_out(usize                                        count,
                                      const std::vector<sema::pattern::row_input>& rows,
                                      const operand& scrutinee) -> std::vector<bool>;
    // Notes what arm `arm` captures by value from behind a reference, which copies it
    auto note_copied(inst_id                                inst,
                     usize                                  arm,
                     const std::vector<pattern::row_input>& rows,
                     gsl::span<const ref>                   subjects) -> void;
    // The variants the rows before `row` take whatever they hold
    [[nodiscard]] static auto covered_before(const std::vector<pattern::row_input>& rows,
                                             const pattern::row_input& row) -> std::vector<usize>;
    // Notes what arm `arm` captures by value of each temporary the match tests
    [[nodiscard]] auto note_taken(inst_id                                inst,
                                  usize                                  arm,
                                  const std::vector<pattern::row_input>& rows,
                                  gsl::span<const ref>                   subjects) -> result<void>;
    [[nodiscard]] auto emit_match(inst_id                                      inst,
                                  const std::vector<match_arm>&                arms,
                                  const std::vector<sema::pattern::row_input>& rows,
                                  const sema::pattern::decision_tree&          tree,
                                  gsl::span<const match_subject>               subjects,
                                  const source&                                src,
                                  stdx::option<u32>                            binding_else,
                                  bool destructures) -> result<operand>;
    [[nodiscard]] auto scrutinee_address(ref            operand_ref,
                                         const operand& scrutinee,
                                         types::type&   type,
                                         bool           aggregate,
                                         bool           aliased,
                                         const source&  src) -> result<match_root>;
    // Where a compile-time `match` takes its scrutinee apart, when a capture aliases it
    [[nodiscard]] auto
    comptime_scrutinee(ref operand_ref, const operand& scrutinee, const source& src)
        -> result<stdx::option<comptime_alias>>;
    // Whether `r` names a `mut?` parameter, whose argument has its caller's mutability
    [[nodiscard]] auto names_poly_param(ref r, const source& src) -> result<bool>;
    [[nodiscard]] auto occurrence_address(const match_lowering& m, usize occ) -> result<gir::value>;
    [[nodiscard]] auto emit_decision(const match_lowering& m, usize node) -> result<void>;
    [[nodiscard]] auto slot_operand(const capture_slot& slot) -> operand;
    // Binds the names an arm's patterns capture to the arm's slots
    void bind_slots(const match_lowering& m, usize arm, bool read_only = false);

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
