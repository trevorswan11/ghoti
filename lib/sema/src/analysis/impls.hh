#pragma once

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "conversions.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class impls {
  public:
    explicit impls(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_interface_decl(inst_id inst) -> result<operand>;

  private:
    analyzer& a_;
};

namespace comp {

class impls {
  public:
    using impl_choice = compilation::impl_choice;

    explicit impls(compilation& c) noexcept : c_{c} {}

    auto register_impl(const unit& u, decl_id decl) -> void;
    // Analyzes a plain impl's members, which are roots as every non-generic declaration is
    auto analyze_impl_roots(const unit& u, decl_id decl) -> void;
    // Queues the defaults a type's derived impls take, those generic themselves, for their check
    auto note_derived_defaults(types::type& target) -> void;
    // Checks the derives `target`'s own declaration carries, where it is declared
    auto check_own_derives(types::type& target) -> void;
    // The generic `I.f` is as a value, one per interface method
    [[nodiscard]] auto interface_dispatcher(nominal& iface, std::string_view name) -> generic_fn&;
    // The interfaces with a `name` that blanket impls give `subject` for having `bounds` alone
    [[nodiscard]] auto given_by_bounds(const unit&                                  user,
                                       types::type&                                 subject,
                                       gsl::span<const gsl::not_null<types::type*>> bounds,
                                       std::string_view                             name)
        -> result<std::vector<gsl::not_null<types::type*>>>;
    // `impls_naming` for a member read in `user`: only its program's, before the prelude's for all
    [[nodiscard]] auto impls_seen_from(const unit& user, types::type& target, std::string_view name)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // The type whose impls `target` has, seen through a reference or a `mut` view
    [[nodiscard]] auto subject_of(types::type& target) -> types::type&;
    // Whether `target`'s own body declares `name`
    [[nodiscard]] auto declares(types::type& target, std::string_view name) -> bool;
    // What an impl's block writes, none for one its target meets by itself
    [[nodiscard]] static auto block_of(const impl_entry& entry)
        -> stdx::option<const namespace_info&>;
    // The declaration of `name` an impl's block writes, if it does
    [[nodiscard]] static auto written_in(const impl_entry& entry, std::string_view name)
        -> stdx::option<decl_id>;
    // Whether `target` has a `name` of its own, from its body or an inherent impl
    [[nodiscard]] auto has_own(const unit& user, types::type& target, std::string_view name)
        -> result<bool>;
    // The bounds an impl's `where` clause puts in force for its members
    [[nodiscard]] auto bounds_of(impl_instance& applied)
        -> result<stdx::option<const bound_scope&>>;
    // Whether an interface declares a method or associated item `name`
    [[nodiscard]] auto interface_names(const nominal& iface, std::string_view name) -> bool;
    // Whether `user` sees an impl for `target` that only its interface fixes
    [[nodiscard]] auto has_open_impls(const unit& user, types::type& target) -> result<bool>;
    // Whether `user` sees any impl that holds for `target`
    [[nodiscard]] auto has_impls(const unit& user, types::type& target) -> result<bool>;
    // The interfaces an impl's target matches `target` for, whether or not the impl holds there
    [[nodiscard]] auto impl_interfaces(types::type& target)
        -> result<std::vector<gsl::not_null<types::type*>>>;
    // Settles the impls whose mistakes a member read of `target` reports, once per type
    [[nodiscard]] auto scan_impls(types::type& target) -> result<void>;
    // The member an applied impl gives its target, a default method or associated item included
    [[nodiscard]] auto impl_member(impl_instance& applied, std::string_view name, const source& use)
        -> result<stdx::option<operand>>;
    // The interface's default for an associated type or constant `name` the impl leaves out
    [[nodiscard]] auto default_associated(impl_instance& applied, std::string_view name)
        -> result<stdx::option<operand>>;
    // `target`'s impl of the interface `iface`, including one whose parameters only `iface` fixes,
    // as `impl(T: type, U: type) Into(U) for T` is for `Into(u64)`
    [[nodiscard]] auto impl_for(types::type& target, types::type& iface)
        -> result<stdx::option<impl_instance&>>;
    // The interface an impl or a derive names, made from `target` where a derive names only a maker
    using target_reader = std::function<result<gsl::not_null<types::type*>>()>;
    [[nodiscard]] auto named_interface(analyzer&                a,
                                       const impl_entry&        entry,
                                       gsl::span<const inst_id> body,
                                       const target_reader&     target,
                                       const source& src) -> result<gsl::not_null<types::type*>>;
    // What the interface constructor `ctor` makes from the type `of`
    [[nodiscard]] auto made_from(analyzer& a, generic_fn& ctor, types::type& of, const source& src)
        -> result<gsl::not_null<types::type*>>;
    // What `target`'s impl of `iface` binds `Output` to, none where the interface has none
    [[nodiscard]] auto output_of(types::type& target, types::type& iface, const source& at)
        -> result<stdx::option<types::type&>>;
    // What a field of type `field` has to implement for a derive of `iface` for `target`
    [[nodiscard]] auto wanted_of_field(types::type& iface, types::type& target, types::type& field)
        -> result<gsl::not_null<types::type*>>;
    // The types the impls of `iface` as it stands are for, whether or not each impl holds
    [[nodiscard]] auto targets_of(types::type& iface)
        -> result<std::vector<gsl::not_null<types::type*>>>;
    // The negative impl by which `target` never implements `iface`, when the narrowest is one
    [[nodiscard]] auto denial_for(types::type& target, types::type& iface)
        -> result<stdx::option<impl_instance&>>;
    // Whether an impl of `iface` names `target`'s own shape, as a blanket impl doesn't, held or not
    [[nodiscard]] auto written_for(types::type& target, types::type& iface) -> result<bool>;
    // Whether `entry`'s target is `n`, asked before its `where` clause or interface matter
    [[nodiscard]] auto targets(const impl_entry& entry, nominal& n) -> result<bool>;
    // Whether `entry` targets a parameter outright, as `impl(T: type) I for T` does
    [[nodiscard]] static auto is_blanket(const impl_entry& entry) -> bool;
    // Whether a blanket impl's module makes an interface argument from `T`, as `Mul(Vec(T)) for T`
    [[nodiscard]] auto makes_own_argument(const impl_entry& entry) -> bool;
    // Whether `fn` is written for no type in particular: a blanket impl's or an interface's default
    [[nodiscard]] auto is_for_any(const instance& fn) -> bool;
    // Whether `entry` targets a declared struct, union or enum, or a constructor of one
    [[nodiscard]] auto targets_nominal(const impl_entry& entry) -> bool;
    // Compares the impls of each interface once all are registered: one whose pattern another's
    // covers wins for the types it names, and any other overlap is reported where it's written
    auto check_impl_coherence() -> void;
    // Interfaces solved from a call's arguments
    struct solved_interfaces {
        std::vector<gsl::not_null<types::type*>> interfaces{};
        // What each impl a result has yet to finish takes, a type left out where that is open
        std::vector<std::vector<stdx::option<types::type&>>> waiting{};
    };
    // Whether impls only their interface fixes give a type a method, and by one constructor
    enum class bound_method : u8 {
        NONE,
        ONE_CONSTRUCTOR,
        UNRELATED,
    };

    // How such impls `user` sees give `owner` a `name`, counting only the constructor of `like`
    [[nodiscard]] auto interface_bound_method(const unit&                user,
                                              types::type&               owner,
                                              std::string_view           name,
                                              stdx::option<types::type&> like = {})
        -> result<bound_method>;
    // The functions such impls write as `name`
    [[nodiscard]] auto
    interface_bound_functions(const unit& user, types::type& owner, std::string_view name)
        -> result<std::vector<std::pair<gsl::not_null<const unit*>, inst_id>>>;
    // The interfaces of such impls whose `name` takes `given`, which solves their open parameters
    [[nodiscard]] auto interfaces_by_arguments(const unit&                                 user,
                                               types::type&                                owner,
                                               std::string_view                            name,
                                               gsl::span<const stdx::option<types::type&>> given,
                                               bool on_value) -> result<solved_interfaces>;
    // The impls giving `owner` a method `name` whose result `gives` accepts, each with its one open
    // parameter taken from `wanted`, as `let y: u64 = x.into()` picks `Into(u64)`
    [[nodiscard]] auto impls_by_result(const unit&                                      user,
                                       types::type&                                     owner,
                                       std::string_view                                 name,
                                       types::type&                                     wanted,
                                       const std::function<result<bool>(types::type&)>& gives,
                                       const source&                                    use)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // The fix deriving `iface` for `target`, when every member of `iface` has a default
    [[nodiscard]] auto derive_fix_for(types::type& target, types::type& iface)
        -> result<stdx::option<diagnostic_fix>>;
    // Checks each method a parameterized impl writes against the impl's `where` bounds
    auto check_bounded_impl(const impl_entry& entry) -> void;
    // The interface an impl implements with its parameters as `params`, or a derive for `target`
    [[nodiscard]] auto impl_interface(const impl_entry&          entry,
                                      gsl::span<const ip::index> params = {},
                                      stdx::option<types::type&> target = stdx::none)
        -> result<stdx::option<types::type&>>;
    // Binds an impl's parameters and target in the analyzer of one of its members
    auto enter_impl(impl_instance& applied, analyzer& a) -> void;
    // The impls that hold among the groups `chosen` picks, in the order they were registered
    [[nodiscard]] auto chosen_impls(types::type& target, const impl_choice& chosen)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // What an impl's member functions see of their target
    [[nodiscard]] auto impl_context(impl_instance& applied) -> member_context;

  private:
    // An impl of a conversion a program writes, and what it is for
    struct conversion_impl {
        gsl::not_null<const impl_entry*> entry;
        conversions::made                as;
        gsl::not_null<types::type*>      target;
        // Whether a parameterized one is for what converts without it
        bool already;
    };

    // Reports a conversion no program may write: `Into`, or one that needs no impl
    auto check_conversion_impl(const conversion_impl& written) -> void;
    // The impls only their interface fixes that write a `name`: a program's, then the prelude's
    [[nodiscard]] auto bound_entries(const unit& user, types::type& subject, std::string_view name)
        -> result<std::array<std::vector<gsl::not_null<const impl_entry*>>, 2>>;
    // The types a method takes where the parameters `bound` leaves out don't matter
    [[nodiscard]] auto params_known(const impl_entry&                        entry,
                                    decl_id                                  decl,
                                    gsl::span<const stdx::option<ip::index>> bound,
                                    bool on_value) -> std::vector<stdx::option<types::type&>>;

  private:
    using ctor_call                 = compilation::ctor_call;
    using derived_requirement_entry = compilation::derived_requirement_entry;
    using impl_group                = compilation::impl_group;
    using impl_pattern              = compilation::impl_pattern;
    using impl_unification          = compilation::impl_unification;
    using matched_impls             = compilation::matched_impls;
    using pair_stack                = compilation::pair_stack;
    using type_set_t                = compilation::type_set_t;
    using var_vec_t                 = compilation::var_vec_t;

  private:
    // A plain impl applied to its one target
    [[nodiscard]] auto plain_impl(const impl_entry& entry) -> result<stdx::option<impl_instance&>>;
    // `target`'s impls that could give it a member `name`, the rest left unsettled
    [[nodiscard]] auto impls_naming(types::type& target, std::string_view name)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // Puts an impl that writes nothing in place of a blanket one `target`'s own methods meet
    auto yield_to_own(types::type& target, std::vector<gsl::not_null<impl_instance*>>& found)
        -> void;
    // `entry` applied to `target`, if it holds there
    [[nodiscard]] auto applied_impl(const impl_entry& entry, types::type& target)
        -> result<stdx::option<impl_instance&>>;
    // Applies `entry` to `target` if it holds there, adding the instance to `found`
    // `wanted` is the interface asked for, which fixes parameters the target doesn't
    [[nodiscard]] auto apply_impl(const impl_entry&                           entry,
                                  types::type&                                target,
                                  std::vector<gsl::not_null<impl_instance*>>& found,
                                  stdx::option<types::type&> wanted = {}) -> result<void>;
    // `entry` with its parameters bound for `target`, before its `where` clause is asked
    [[nodiscard]] auto
    match_impl(const impl_entry& entry, types::type& target, stdx::option<types::type&> wanted = {})
        -> result<stdx::option<impl_instance&>>;
    // Counts an impl whose interface or `where` clause is read, which may ask the same of another
    [[nodiscard]] auto begin_applying(const impl_entry& entry) -> result<void>;
    auto               end_applying() -> void;
    // Whether a matched impl's `where` clause and a derive's fields let it apply
    [[nodiscard]] auto impl_holds(impl_instance& matched, stdx::option<types::type&> wanted = {})
        -> result<bool>;
    // Records that `entry`'s block applies to `target`, for completion to list its members
    auto note_applied_impl(const impl_entry& entry, const types::type& target) -> void;
    // The derives a nested or local type's own declaration carries
    [[nodiscard]] auto own_derives(types::type& target)
        -> std::vector<gsl::not_null<const impl_entry*>>;
    // The impl of `required` that a derive of `entry`'s interface brings along
    [[nodiscard]] auto derived_requirement(const impl_entry& entry, types::type& required)
        -> const impl_entry&;
    // Whether every field of a derived impl's target implements the derived interface
    [[nodiscard]] auto derived_fields_hold(impl_instance& applied) -> result<bool>;
    [[nodiscard]] auto shared_beside(const types::type& iface)
        -> result<stdx::option<types::type&>>;
    // The type a module declares as `name` beside its interface
    [[nodiscard]] auto type_beside(const types::type& iface, std::string_view name)
        -> result<stdx::option<types::type&>>;
    // The `Skip` marker that leaves a field out of a derive of `iface`
    [[nodiscard]] auto skip_marker_for(types::type& iface, const unit& u, const source& at)
        -> result<gsl::not_null<types::type*>>;
    // Resolves each default `impl` leaves to its interface, queueing the generic ones
    auto analyze_defaults(impl_instance& impl) -> void;
    // An impl of a target built from values a check leaves unknown, as `@Int(s, n)` is
    [[nodiscard]] auto
    impl_over_unknown(const impl_entry& entry, types::type& target, std::vector<ip::index> params)
        -> result<gsl::not_null<impl_instance*>>;
    // The stand-in check of a parameterized impl's written methods
    [[nodiscard]] auto bounded_impl_methods(const impl_entry& entry) -> result<void>;
    // Bounds an impl's stand-ins by its `where` clause, and tells whether any is bounded
    [[nodiscard]] auto bound_impl_stand_ins(analyzer&                                    a,
                                            const impl_entry&                            entry,
                                            gsl::span<const gsl::not_null<types::type*>> stand_ins,
                                            bool unbounded_dependent) -> result<bool>;
    // Whether a plain impl names a declaration whose value is still resolving
    [[nodiscard]] auto resolving_target(const impl_entry& entry) const -> bool;
    // The impl's parameter values for `target`, none when the impl doesn't apply to it
    // `partial`, when given, takes what the target binds of an impl that needs an interface
    [[nodiscard]] auto impl_params_for(const impl_entry&                     entry,
                                       types::type&                          target,
                                       stdx::option<types::type&>            wanted  = {},
                                       std::vector<stdx::option<ip::index>>* partial = nullptr)
        -> result<stdx::option<std::vector<ip::index>>>;
    // Whether the interface `call` of an impl names `param`, directly or in a ctor call inside
    [[nodiscard]] auto pattern_mentions(const impl_entry& entry, inst_id call, inst_id param)
        -> result<bool>;
    // The module `inst` of an impl's target names, as `std.sync` does
    [[nodiscard]] auto module_named(const impl_entry& entry, inst_id inst)
        -> result<stdx::option<module_ref>>;
    // The ctor an impl target's call names, with the arguments written
    [[nodiscard]] auto called_ctor(const impl_entry& entry, inst_id call)
        -> result<stdx::option<ctor_call>>;
    // Binds an impl's parameter in `a`, a pack parameter to the values its array holds
    auto bind_impl_param(analyzer& a, const module_t& m, inst_id param, ip::index value) -> void;
    // A pack's values as one array, which an impl binds a pack parameter to
    [[nodiscard]] auto pack_array(gsl::span<const ip::index> values) -> ip::index;
    // Matches `call` to `target`'s ctor instance at any depth, binding named params
    [[nodiscard]] auto unify_impl_target(const impl_entry&        entry,
                                         gsl::span<const inst_id> params,
                                         inst_id                  call,
                                         types::type&             target,
                                         impl_unification&        unified) -> result<bool>;
    // Matches an impl target written as a constructor or indirect type
    [[nodiscard]] auto unify_impl_shape(const impl_entry&        entry,
                                        gsl::span<const inst_id> params,
                                        inst_id                  shape,
                                        types::type&             target,
                                        impl_unification&        unified) -> result<bool>;
    // The type an impl's value parameter declares
    [[nodiscard]] auto impl_param_type(const impl_entry& entry, inst_id param)
        -> result<gsl::not_null<types::type*>>;
    [[nodiscard]] auto impl_symbol_prefix(const impl_entry& entry, types::type& target)
        -> std::string;
    // A symbol-safe spelling of a type with no declaration, its nominal parts by their prefixes
    [[nodiscard]] auto structural_symbol(const types::type& t) -> std::string;
    // The interface's default method `name` instantiated for an impl's target
    [[nodiscard]] auto default_method(impl_instance& applied, std::string_view name)
        -> result<stdx::option<operand>>;
    // Binds a stand-in to what it stands for, unless that would hold the stand-in itself
    [[nodiscard]] auto
    bind_stand_in(types::type& stand_in, types::type& to, const type_set_t& vars, var_vec_t& bound)
        -> bool;
    // True if `a` and `b` unify, binding stand-ins in `vars` and treating others as rigid
    [[nodiscard]] auto
    unify_patterns(types::type& a, types::type& b, const type_set_t& vars, var_vec_t& bound)
        -> bool;
    [[nodiscard]] auto unify_patterns(types::type&      a,
                                      types::type&      b,
                                      const type_set_t& vars,
                                      var_vec_t&        bound,
                                      pair_stack&       open) -> bool;
    // The bound in `bounds` no type can meet: one beside its own `!I` or a negative impl over it
    [[nodiscard]] auto contradiction_in(gsl::span<const gsl::not_null<types::type*>> bounds,
                                        const unit& owner) -> result<stdx::option<disjoint_proof>>;
    // Why no type meets both impls' bounds, read off the stand-ins their patterns unify
    [[nodiscard]] auto disjoint_by_bounds(const impl_pattern& first, const impl_pattern& second)
        -> result<stdx::option<disjoint_proof>>;
    // Matches every impl to `target` without asking any `where` clause
    [[nodiscard]] auto match_impls(types::type& target) -> result<gsl::not_null<matched_impls*>>;
    // The narrowest impl of `iface` among those whose parameters only the interface fixes
    [[nodiscard]] auto interface_bound_impl(types::type& target, types::type& iface)
        -> result<stdx::option<impl_instance&>>;
    // The impls of one group that hold for `target`, most specific only
    [[nodiscard]] auto settle_impls(types::type& target, impl_group& group)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // Checks the impls that hold for `target`, again later when the errors are dropped
    auto check_held(types::type&                                   target,
                    stdx::option<types::type&>                     iface,
                    gsl::span<const gsl::not_null<impl_instance*>> held) -> void;
    // `match_impl` and `impl_holds` with nothing known yet
    [[nodiscard]] auto
    match_anew(const impl_entry& entry, types::type& target, stdx::option<types::type&> wanted)
        -> result<stdx::option<impl_instance&>>;
    [[nodiscard]] auto decide_holds(impl_instance& matched) -> result<bool>;
    // Whether a group's impls or its interface could give a member `name`
    [[nodiscard]] auto group_names(const impl_group& group, std::string_view name) -> bool;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
