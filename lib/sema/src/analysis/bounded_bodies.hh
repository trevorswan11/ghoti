#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class bounded_bodies {
  public:
    explicit bounded_bodies(analyzer& a) noexcept : a_{a} {}

    // Analyzes a bounded generic's body over stand-ins for its where-bounded type parameters
    [[nodiscard]] auto check_bounded_body(generic_fn& g, bool judged) -> result<void>;
    // A method call on a stand-in, through its bounds' signatures; none when it isn't one
    [[nodiscard]] auto call_stand_in(const operand&             object,
                                     std::string_view           name,
                                     gsl::span<const ref>       args,
                                     const source&              src,
                                     stdx::option<types::type&> through = {})
        -> result<stdx::option<operand>>;
    // Reports a field read on a stand-in, which its bounds never give
    [[nodiscard]] auto stand_in_field(types::type& object, std::string_view name, const source& src)
        -> result<void>;
    // A binary operator with a stand-in operand, none when neither side is one
    [[nodiscard]] auto
    stand_in_binary(inst_id inst, tag t, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // A unary operator on a stand-in, none when the operand isn't one
    [[nodiscard]] auto stand_in_unary(inst_id inst, tag t, const operand& value, const source& src)
        -> result<stdx::option<operand>>;
    // Reports a use of a stand-in its bounds don't allow, with a note at the bound and a fix
    [[nodiscard]] auto exceeds_bounds(const types::type&        stand_in,
                                      std::string               message,
                                      const source&             src,
                                      stdx::option<std::string> needed = stdx::none)
        -> stdx::err<stop>;
    // A runtime value of `type` the check knows nothing about, as a stand-in's method returns
    [[nodiscard]] auto opaque_value(types::type& type) -> operand;
    // Checks a default helper's body over stand-ins, reporting at the call that left defaults off
    [[nodiscard]] auto
    follow_defaults(instance& fn, std::string_view name, types::type& returned, const source& src)
        -> result<operand>;

  private:
    using use_site = analyzer::use_site;

    // Reports an operator on a stand-in, saying which bound would allow it when `needed` names one
    [[nodiscard]] auto exceeds_operator(const types::type&   stand_in,
                                        const stand_in_info& info,
                                        tag                  t,
                                        const std::string&   needed,
                                        const source&        src) -> stdx::err<stop>;
    // Reports an argument that doesn't meet what the interface's method `func` requires of it
    [[nodiscard]] auto
    check_argument_bounds(analyzer&                                    sig,
                          inst_id                                      func,
                          const stand_in_info&                         info,
                          gsl::span<const gsl::not_null<types::type*>> given_types,
                          std::string_view                             name,
                          const source&                                src) -> result<void>;

  private:
    analyzer& a_;
};

namespace comp {

class bounded_bodies {
  public:
    using literals = std::vector<std::pair<gsl::not_null<const unit*>, inst_id>>;

    explicit bounded_bodies(compilation& c) noexcept : c_{c} {}

    // A new stand-in for the type parameter `name` of the generic `generic`
    [[nodiscard]] auto make_stand_in(const unit&      owner,
                                     std::string_view name,
                                     std::string_view generic) -> types::type&;
    // The value of the parameter `name` of `type`, unknown to a check that holds for every value
    [[nodiscard]] auto unknown_value(std::string_view name, types::type& type) -> ip::index;
    // What a bounded-body check knows of `t`, a stand-in or a qualified copy of one
    [[nodiscard]] auto stand_in_of(const types::type& t) -> stdx::option<stand_in_info&>;
    // The stand-in a type is or holds, which no instance outside a check may take
    [[nodiscard]] auto stand_in_within(types::type& t, u32 depth = 0) -> stdx::option<types::type&>;
    // Records that a type built from a stand-in implements `iface` and what it requires
    auto add_stand_in_fact(types::type& subject, types::type& iface) -> void;
    // What the clauses in force say `subject` implements
    [[nodiscard]] auto facts_of(const types::type& subject) const
        -> std::vector<gsl::not_null<types::type*>>;
    // Bounds a stand-in by `iface`, written at `at`, until `undo_bounds` takes it back
    auto add_bound(stand_in_info& info, types::type& iface, const source& at) -> void;
    // Says whether a check judges `info`'s uses, which an unbounded parameter's it doesn't
    auto set_dependent(stand_in_info& info, bool dependent) -> void;
    // The literals whose bodies are being checked, outermost first
    [[nodiscard]] auto in_check() noexcept -> literals&;
    // Checks a generic's body against its `where` bounds, keeping only the uses they don't allow
    auto check_bounded_body(generic_fn& g) -> void;
    // A type the check knows nothing about, whose uses aren't judged
    [[nodiscard]] auto dependent_type(std::string_view name) -> operand;
    // A compile-time value of `type` the check doesn't know
    [[nodiscard]] auto unknown_of(types::type& type) -> ip::index;
    // Checks a method of a type built over stand-ins, needing bounds of its own unless `judged`
    auto check_method(const operand& method, bool judged) -> void;
    // Checks the methods `type` declares, and those of the types declared in it
    auto check_members(types::type& type, bool judged) -> void;
    // Queues a generic for its bounded-body check, once
    auto note_bounded_generic(generic_fn& g) -> void;
    // Queues a method that is generic itself
    auto note_if_generic(const operand& method) -> void;
    // Queues a parameterized impl for its bounded-body check, once
    auto note_bounded_impl(const impl_entry& entry) -> void;
    // Analyzes a function's body into a GIR function nothing keeps, as a check's last step
    auto analyze_scratch(instance& fn) -> void;
    // Runs `check` speculatively, keeping only the uses of stand-ins their bounds don't allow
    auto run_bounded_check(const std::function<void()>& check) -> void;
    // Runs `work` with stand-ins allowed as a check does, keeping nothing it reports
    auto with_stand_ins(const std::function<void()>& work) -> void;
    // Bounds each stand-in by what a `where` clause says of it, false when that can't be read
    auto bound_by_clause(analyzer& sig, const module_t& m, gsl::span<const where_check> clause)
        -> bool;
    // Runs every queued bounded-body check, once nothing else is being analyzed
    auto check_bounded_generics() -> void;

  private:
    // Adds `iface` and every interface it requires of `subject` to `info`'s bounds, unlogged
    auto add_required(stand_in_info& info, stdx::option<types::type&> subject, types::type& iface)
        -> void;
    // Takes back every bound added since the log held `mark` entries
    auto undo_bounds(usize mark) -> void;
    // Marks `info`'s stand-in move-only unless it is unjudged or `Copy` is among its bounds
    auto settle_copy(const stand_in_info& info) -> void;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
