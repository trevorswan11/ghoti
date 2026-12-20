#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <magic_enum/magic_enum.hpp>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/id.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/module.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/module.hh"
#include "compiler/module/text_shift.hh"
#include "compiler/sema/analysis/comptime.hh"
#include "compiler/sema/analysis/continuation.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/suppressions.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/float_math.hh"

namespace ghoti::sema::analysis {

class analyzer;

// A function `@export` defines under another symbol
struct function_export {
    gsl::not_null<instance*> fn;
    std::string              name;
    bool                     weak{false};
    ast::symbol_visibility   visibility{ast::symbol_visibility::DEFAULT};
    located_span             site;
    // Exported by the program's entry code, whose C `main` stands in for the program's
    bool from_start{false};
    // The unit whose `@export` this is, set when it is added
    u32 unit{0};
};

// A call `@call` gave a modifier, checked once every function it can name is analyzed
struct modified_call {
    gsl::not_null<const unit*>       owner;
    source                           at;
    gsl::not_null<gir::function*>    caller;
    gsl::not_null<gir::instruction*> call;
};

class compilation {
  public:
    // What a speculative compile-time evaluation could leave behind, so it can be undone
    struct speculation {
        usize        diagnostics;
        usize        logs;
        usize        memo;
        usize        failed_decls;
        usize        broken_impls;
        bool         runtime_site;
        u32          outer_allocs;
        compilation& owner;

        speculation(compilation& comp) noexcept;
        ~speculation();
        MAKE_PINNED(speculation);
    };

    // A note for the type errors reported at one place, not those of what is analyzed on the way
    struct origin_hint {
        diagnostic_note                     note;
        gsl::not_null<const mod::module_t*> origin;
        source_span                         span;
    };

    using type_set_t = ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>;
    using var_vec_t =
        std::vector<std::pair<gsl::not_null<const sema::type*>, gsl::not_null<sema::type*>>>;
    // A unit with one of its declarations
    using placed_decl = std::pair<gsl::not_null<const unit*>, decl_id>;

  public:
    compilation(sema::context& ctx, const program& prog, const analyze_options& opts);
    // An analysis layered over the frozen `parent`: it starts from everything the parent found,
    // adds `prog`'s modules as its own units, and leaves what the parent made unwritten
    compilation(sema::context&         ctx,
                const program&         prog,
                const analyze_options& opts,
                const compilation&     parent);
    // Ends the compile-time frames still suspended before what they use goes
    ~compilation();
    MAKE_PINNED(compilation);

    // `keep` leaves the GIR here for an analysis layered over this one, so the outcome has none
    [[nodiscard]] auto run(bool keep = false) -> outcome;
    // Resolves what a layer would otherwise have to finish in place, then seals what was made
    auto               freeze() -> void;
    [[nodiscard]] auto is_frozen() const noexcept -> bool { return frozen_; }
    // A hash of the state a layer over this analysis must leave as it is, for checking that it did
    [[nodiscard]] auto sealed_digest() const -> u64;
    // Whether this analysis added `u`, rather than a parent's
    [[nodiscard]] auto owns(const unit& u) const noexcept -> bool {
        return u.index >= inherited_units_;
    }
    // The global `symbol` names, here or in a parent's GIR
    [[nodiscard]] auto global_named(std::string_view symbol) const
        -> stdx::option<const gir::global_decl&>;
    // A sealed function's body counts as analyzed once this analysis ran it too
    [[nodiscard]] auto body_analyzed(const instance& fn) const -> bool {
        return fn.analyzed || analyzed_sealed_.contains(&fn);
    }
    // How many of `g`'s instances its own instances made, and whether that ran away
    [[nodiscard]] auto growth_of(generic_fn& g) -> generic_growth&;
    // The number `generic_value_type` gave `g`'s value
    [[nodiscard]] auto value_id_of(const generic_fn& g) const -> u32;

    [[nodiscard]] auto ctx() noexcept -> sema::context& { return ctx_; }
    [[nodiscard]] auto constants() noexcept -> ip::pool& { return ctx_.pool.intern(); }
    [[nodiscard]] auto gir() noexcept -> gir::module_t& { return gir_; }
    [[nodiscard]] auto ptr_bits() const noexcept -> u32 { return ptr_bits_; }
    // True if resolving a module-level initializer, which cannot mutate `comptime let mut`
    [[nodiscard]] auto in_initializer() const noexcept -> bool {
        return !initializers_.empty() && initializers_.back();
    }

    // Keeps an aggregate's AST items with its `@cfg` groups spliced in, for the type viewing them
    template <typename Item>
    [[nodiscard]] auto keep_items(std::vector<Item> items) -> gsl::span<const Item> {
        return *arena_.make<std::vector<Item>>(std::move(items));
    }

    // The declaration's value, analyzing it on first use.
    // A use during its own analysis is a cycle reported at `use`
    [[nodiscard]] auto analyze_decl(const unit& u, decl_id decl, const source& use)
        -> result<operand>;
    // Puts the function's body on the work queue
    auto request_body(instance& fn) -> void;
    // Whether calls to `fn` run only at compile time, since its signature holds types
    [[nodiscard]] auto settle_comptime_only(instance& fn, const unit& u, const source& use)
        -> result<bool>;
    // The function a runtime body declared for `inst`, if it already did
    [[nodiscard]] auto local_function_of(const unit&                u,
                                         inst_id                    inst,
                                         const instance*            enclosing,
                                         gsl::span<const ip::index> captures)
        -> stdx::option<operand>;
    // Declares a function literal of a runtime body, with an environment when it captures
    [[nodiscard]] auto declare_local(const unit& u, const instance& enclosing, local_decl decl)
        -> result<operand>;
    // A compile-time closure, which borrows the places in `env` from the analysis `frame`
    [[nodiscard]] auto declare_comptime_closure(const unit&                        u,
                                                const instance&                    enclosing,
                                                inst_id                            func,
                                                member_context                     member,
                                                std::vector<stdx::option<operand>> env,
                                                u32 frame) -> result<operand>;
    // The body of the closure `type` is, if it is one
    [[nodiscard]] auto closure_body(const sema::type& type) -> stdx::option<instance&>;
    // A function's value at compile time, a copy of it with `captures` folded in
    [[nodiscard]] auto comptime_function(const instance&                fn,
                                         gsl::span<const named_capture> captures)
        -> result<ip::index>;
    // A closure's value at compile time as a function, a copy of its body over the known `env`
    [[nodiscard]] auto closure_function(const instance& body, ip::index env) -> result<ip::index>;
    // Leaves a just-declared function's body off the queue until a runtime use needs it
    auto defer_body(instance& fn) -> void;
    using function_names = ankerl::unordered_dense::map<std::string, gsl::not_null<instance*>>;
    // The function a compile-time value of a symbol in `names` names
    [[nodiscard]] auto named_function(const function_names& names, ip::index value)
        -> stdx::option<instance&>;
    // The function a compile-time function value calls, a copy or the function itself
    [[nodiscard]] auto const_function(ip::index value) -> stdx::option<instance&>;
    // A function's own value at compile time, its symbol
    [[nodiscard]] auto function_value(instance& fn) -> ip::index;
    // The function a compile-time value of its own symbol names
    [[nodiscard]] auto plain_function(ip::index value) -> stdx::option<instance&>;
    // How a monomorph's symbol spells a compile-time argument
    [[nodiscard]] auto mangle_value(ip::index value) -> std::string;
    // The generic local function whose captures `type` holds
    [[nodiscard]] auto closure_generic(const sema::type& type) -> stdx::option<generic_fn&>;
    // The type a generic function's value has, a function type holding what it captures
    [[nodiscard]] auto generic_value_type(generic_fn& g) -> result<gsl::not_null<sema::type*>>;
    // A generic that captures nothing as a compile-time value, which a closure may capture
    [[nodiscard]] auto generic_value(generic_fn& g) -> result<ip::index>;
    // The generic a compile-time value from `generic_value` names
    [[nodiscard]] auto known_generic(ip::index value) -> stdx::option<generic_fn&>;
    // `g(args...)` as a pattern, for a type constructor called with an `auto` among `args`
    [[nodiscard]] auto make_ctor_pattern(const generic_fn&          g,
                                         gsl::span<const ip::index> args,
                                         stdx::option<ip::index>    ctor) -> sema::type&;
    // Whether two compile-time arguments of a type constructor make the same instance
    [[nodiscard]] auto same_argument(ip::index a, ip::index b) -> bool;
    // Why `given` isn't an instance of the ctor `pattern` names with arguments that fit it
    [[nodiscard]] auto ctor_pattern_mismatch(const sema::types::ctor_pattern& pattern,
                                             sema::type& given) -> stdx::option<std::string>;
    // Whether `given` is an instance of the ctor `pattern` names with arguments that fit it
    [[nodiscard]] auto fits_ctor_pattern(const sema::types::ctor_pattern& pattern,
                                         sema::type&                      given) -> bool;
    // A fresh function type of `signature` that `g`'s values have
    [[nodiscard]] auto new_generic_value(generic_fn& g, sema::type& signature) -> sema::type&;
    // `signature` taking an environment of `env_type` by `&mut` first
    [[nodiscard]] auto with_environment(sema::type& signature, sema::type& env_type) -> sema::type&;
    // The type of `fn`'s GIR function, which takes the caller's location last when it is tracked
    [[nodiscard]] auto gir_type(const instance& fn) -> result<gsl::not_null<sema::type*>>;
    // `fn_type` called the C way when it names no convention of its own, as a C symbol is
    [[nodiscard]] auto c_side(sema::type& fn_type) -> sema::type&;

    auto note_literal_digits(ip::index value, stdx::option<std::array<f128, 4>> narrowed) -> void {
        if (!narrowed) {
            literal_digits_.erase(std::to_underlying(value));
            return;
        }
        literal_digits_.insert_or_assign(std::to_underlying(value), *narrowed);
    }

    [[nodiscard]] auto literal_digits_in(ip::index value, float_format format) const
        -> stdx::option<f128> {
        const auto found{literal_digits_.find(std::to_underlying(value))};
        if (found == literal_digits_.end() || format == float_format::QUAD) { return stdx::none; }
        return found->second.at(std::to_underlying(format));
    }

    // A compile-time `@skip` unwinds to its boundary, which takes its message
    auto skip(std::string message) -> stop {
        pending_skip_ = std::move(message);
        return stop::SKIP;
    }
    [[nodiscard]] auto take_skip() -> std::string { return std::exchange(pending_skip_, {}); }

    // An inferred return type that an untyped `return` leaves to the peer of every `return`
    [[nodiscard]] auto infer_peer_return(instance& fn) -> result<void>;
    // The generator a frame belongs to
    [[nodiscard]] auto generator_of(const sema::type& frame) const -> stdx::option<generator_info&>;
    // Analyzes a body whose return type is inferred now, since a caller needs that type
    [[nodiscard]] auto infer_return(instance& fn, const unit& caller, const source& use)
        -> result<void>;
    // The function type a bodyless literal written as a value spells
    [[nodiscard]] auto function_type_of(const unit& u, inst_id func, const member_context& member)
        -> result<operand>;
    // Declares the function `decl`'s `func` value creates, leaving its body for the queue
    [[nodiscard]] auto
    declare_function(const unit& u, decl_id decl, inst_id func, const member_context& member = {})
        -> result<operand>;
    // Entry (entry.cc)
    // Records an `@export`, reporting a symbol already exported by another function
    [[nodiscard]] auto add_export(const unit& u, function_export exported, const source& src)
        -> result<void>;
    // Gives each exported function its symbol and aliases
    auto apply_exports() -> void;
    // What `@export` and `export` declarations export, the latter by symbol as (unit, declaration)
    [[nodiscard]] auto exports() const noexcept -> gsl::span<const function_export> {
        return exports_;
    }
    [[nodiscard]] auto exported_names() const noexcept -> const auto& { return exported_names_; }
    [[nodiscard]] auto unit_at(u32 index) const -> const unit& { return *units_[index]; }
    // The program's root module and its entry code, when it is attached
    [[nodiscard]] auto root_unit() const -> const unit&;
    [[nodiscard]] auto start_unit() const -> stdx::option<const unit&>;
    [[nodiscard]] auto units() const noexcept {
        return units_ | std::views::transform(
                            [](gsl::not_null<const unit*> u) -> const unit& { return *u; });
    }
    // A module-level declaration of `u` named `name`, analyzed
    [[nodiscard]] auto named_decl(const unit& u, std::string_view name, const source& use)
        -> stdx::option<result<operand>>;
    // Whether a call to `fn` may drop its result
    [[nodiscard]] auto is_discardable(instance& fn) -> bool;
    // A compile-time argument as a call would write it, a struct naming only its changed fields
    [[nodiscard]] auto display_value(ip::index value) -> std::string;
    // Whether `fn` is `@[track_caller]`, so a call passes it the caller's location last
    [[nodiscard]] auto tracks_caller(const instance& fn) const -> bool;
    // Reports `fn` used as a value at `src` of `u` when it is tracked, which only a call can pass
    [[nodiscard]] auto reject_tracked_value(const instance& fn, const unit& u, const source& src)
        -> result<void>;
    // Per unit, whether the test build runs its tests
    [[nodiscard]] auto test_units() const -> std::vector<bool>;
    // Analyzes a `test` block into a test function
    auto analyze_test(const unit& u, decl_id decl) -> void;

    // Modules (modules.cc)
    // The module an import of `u` loads, reached through the name `name`
    [[nodiscard]] auto import_target(const unit& u, import_id import, std::string_view name)
        -> result<operand>;
    // The module-level declaration `name` of `m`
    [[nodiscard]] auto
    module_member(const module_ref& m, std::string_view name, const unit& user, const source& src)
        -> result<operand>;
    [[nodiscard]] auto prelude_module() -> stdx::option<module_ref>;
    // The math kernel `name`, like `sin_f64`, which folds its builtin as compiler_rt computes it
    [[nodiscard]] auto
    math_kernel(math_function function, std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<instance*>>;
    // Whether a compile-time call is running
    [[nodiscard]] auto in_comptime_call() const noexcept -> bool { return !calls_.empty(); }

    // Compile-time frames (frames.cc)
    // A compile-time frame of the `gen fn` or `async fn` instance `fn` called with `args`
    [[nodiscard]] auto
    make_frame(instance& fn, std::vector<ip::index> args, const unit& caller, const source& src)
        -> result<u32>;
    // Runs frame `id` to its next suspension, giving what it handed back
    [[nodiscard]] auto
    resume_frame(u32 id, resume_request request, const unit& caller, const source& src)
        -> result<operand>;
    // Suspends the frame running now, handing back `value`, and gives what resumes it
    [[nodiscard]] auto suspend_frame(operand value) -> resume_request;
    // The frame whose body runs now, none for the analysis's own evaluation
    [[nodiscard]] auto running_frame() const noexcept -> stdx::option<u32> {
        return running_frame_;
    }
    // Whether `value` holds a compile-time frame, which never reaches runtime
    [[nodiscard]] auto holds_comptime_frame(ip::index value) -> bool;
    // Starts reading the return type of the instance `key` names, which may call the generic again
    [[nodiscard]] auto enter_return_type(const instance_key& key, const unit& u, const source& src)
        -> result<void>;
    auto               leave_return_type() -> void { return_types_.pop_back(); }
    [[nodiscard]] auto comptime_read() const noexcept -> const comptime_reads& {
        return comptime_read_;
    }
    [[nodiscard]] auto is_prelude(const unit& u) const noexcept -> bool {
        return prelude_unit_ && u.index == *prelude_unit_;
    }
    // The prelude, or its source file analyzed as a module of its own, as an editor opens it
    [[nodiscard]] auto is_prelude_source(const unit& u) const -> bool {
        const auto& path{u.source->path};
        return is_prelude(u) ||
               (path.filename() == "builtin.gh" && path.parent_path().filename() == "compiler");
    }

    // Impls (impls.cc)
    auto register_impl(const unit& u, decl_id decl) -> void;
    // Analyzes a plain impl's members, which are roots as every non-generic declaration is
    auto analyze_impl_roots(const unit& u, decl_id decl) -> void;
    // A plain impl applied to its one target
    [[nodiscard]] auto plain_impl(const impl_entry& entry) -> result<stdx::option<impl_instance&>>;
    // The generic `I.f` is as a value, one per interface method
    [[nodiscard]] auto interface_dispatcher(nominal& iface, std::string_view name) -> generic_fn&;
    // Every impl whose target is `target`, applied to it
    [[nodiscard]] auto impls_of(sema::type& target)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // `target`'s impls of `iface` alone, which leaves its other interfaces' impls unsettled
    [[nodiscard]] auto impls_of(sema::type& target, sema::type& iface)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // `target`'s impls that could give it a member `name`, the rest left unsettled
    [[nodiscard]] auto impls_naming(sema::type& target, std::string_view name)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // `impls_naming` for member lookup in `user`, ignoring impls from other co-analyzed programs
    [[nodiscard]] auto impls_seen_from(const unit& user, sema::type& target, std::string_view name)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // Whether `user` sees any impl that holds for `target`
    [[nodiscard]] auto has_impls(const unit& user, sema::type& target) -> result<bool>;
    // The interfaces an impl's target matches `target` for, whether or not the impl holds there
    [[nodiscard]] auto impl_interfaces(sema::type& target)
        -> result<std::vector<gsl::not_null<sema::type*>>>;
    // `entry` applied to `target`, if it holds there
    [[nodiscard]] auto applied_impl(const impl_entry& entry, sema::type& target)
        -> result<stdx::option<impl_instance&>>;
    // Settles the impls whose mistakes a member read of `target` reports, once per type
    [[nodiscard]] auto scan_impls(sema::type& target) -> result<void>;
    // The member an applied impl gives its target, a default method or associated item included
    [[nodiscard]] auto impl_member(impl_instance& applied, std::string_view name, const source& use)
        -> result<stdx::option<operand>>;
    // The target's own function named for one of the interface's methods, which meets it
    [[nodiscard]] auto body_method_for(const impl_instance& applied, std::string_view name)
        -> stdx::option<body_method>;
    // The interface's default for an associated type or constant `name` the impl leaves out
    [[nodiscard]] auto default_associated(impl_instance&   applied,
                                          std::string_view name,
                                          const source&    use) -> result<stdx::option<operand>>;

    // Conformance (conformance.cc)
    // Reports what the impls applied to `target` get wrong, the first time any is applied
    auto check_impls(sema::type&                                    target,
                     stdx::option<sema::type&>                      iface,
                     gsl::span<const gsl::not_null<impl_instance*>> applied) -> void;
    // Reports what an interface's impl lacks, adds, or declares differently from it
    auto check_conformance(impl_instance& applied) -> void;
    // Reports a method signature of an interface whose types can't hold their values
    auto check_interface(nominal& iface) -> void;
    // The interfaces `interface : A + B` requires, each reported once if it isn't an interface
    [[nodiscard]] auto interface_requirements(nominal& iface)
        -> gsl::span<const interface_requirement>;
    // Applies `entry` to `target` if it holds there, adding the instance to `found`
    // `wanted` is the interface asked for, which fixes parameters the target doesn't
    [[nodiscard]] auto apply_impl(const impl_entry&                           entry,
                                  sema::type&                                 target,
                                  std::vector<gsl::not_null<impl_instance*>>& found,
                                  stdx::option<sema::type&> wanted = {}) -> result<void>;
    // `entry` with its parameters bound for `target`, before its `where` clause is asked
    [[nodiscard]] auto
    match_impl(const impl_entry& entry, sema::type& target, stdx::option<sema::type&> wanted = {})
        -> result<stdx::option<impl_instance&>>;
    // Whether a matched impl's `where` clause and a derive's fields let it apply
    [[nodiscard]] auto impl_holds(impl_instance& matched, stdx::option<sema::type&> wanted = {})
        -> result<bool>;
    // Whether an interface declares a method or an associated item `name`
    [[nodiscard]] auto interface_names(const nominal& iface, std::string_view name) -> bool;
    // `target`'s impl of the interface `iface`, including one whose parameters only `iface` fixes,
    // as `impl(T: type, U: type) Into(U) for T` is for `Into(u64)`
    [[nodiscard]] auto impl_for(sema::type& target, sema::type& iface)
        -> result<stdx::option<impl_instance&>>;
    // Compares the impls of each interface once all are registered: one whose pattern another's
    // covers wins for the types it names, and any other overlap is reported where it's written
    auto check_impl_coherence() -> void;
    // Records that `entry`'s block applies to `target`, for completion to list its members
    auto note_applied_impl(const impl_entry& entry, const sema::type& target) -> void;
    // Whether `more` covers fewer types than `less`, so it's the impl a type both name takes
    [[nodiscard]] auto more_specific(const impl_entry& more, const impl_entry& less) const -> bool {
        return specific_over_.contains({&more, &less});
    }
    // Whether an impl the interface fixes, as `Into(U)`, declares `name` for `owner`
    [[nodiscard]] auto has_interface_bound_method(sema::type& owner, std::string_view name)
        -> result<bool>;
    // The impls giving `owner` a method `name` that returns `wanted`, each with its one open
    // parameter taken from `wanted`, as `let y: u64 = x.into()` picks `Into(u64)`
    [[nodiscard]] auto
    impls_by_result(sema::type& owner, std::string_view name, sema::type& wanted, const source& use)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // The impl of `required` that a derive of `entry`'s interface brings along
    [[nodiscard]] auto derived_requirement(const impl_entry& entry, sema::type& required)
        -> const impl_entry&;
    // Whether every field of a derived impl's target implements the derived interface
    [[nodiscard]] auto derived_fields_hold(impl_instance& applied) -> result<bool>;
    // The fix deriving `iface` for `target`, when every member of `iface` has a default
    [[nodiscard]] auto derive_fix_for(sema::type& target, sema::type& iface)
        -> result<stdx::option<diagnostic_fix>>;
    // The `Skip` marker that leaves a field out of a derive of `iface`
    [[nodiscard]] auto skip_marker_for(sema::type& iface, const unit& u, const source& at)
        -> result<gsl::not_null<sema::type*>>;
    // Whether `target` implements `iface` and every interface it requires
    [[nodiscard]] auto implements(sema::type& target, sema::type& iface) -> result<bool>;
    // Why `target` misses a bound `I(Name = T)` whose interface it implements, if it does
    [[nodiscard]] auto unmet_binding(sema::type& target, sema::type& iface)
        -> result<stdx::option<std::string>>;
    // Which of `builtin`'s comparison interfaces `iface` is, if it is one
    [[nodiscard]] auto comparison_of(const sema::type& iface) -> stdx::option<comparison>;

    // Bounded bodies (bounded_bodies.cc)
    // A new stand-in for the type parameter `name` of the generic `generic`
    [[nodiscard]] auto make_stand_in(const unit&      owner,
                                     std::string_view name,
                                     std::string_view generic) -> sema::type&;
    // What a bounded-body check knows of `t`, a stand-in or a qualified copy of one
    [[nodiscard]] auto stand_in_of(const sema::type& t) -> stdx::option<stand_in_info&>;
    // The stand-in a type is or holds, which no instance outside a check may take
    [[nodiscard]] auto stand_in_within(sema::type& t, u32 depth = 0) -> stdx::option<sema::type&>;
    // Records that a type built from a stand-in implements `iface` and what it requires
    auto add_stand_in_fact(sema::type& subject, sema::type& iface) -> void;
    // Adds `iface` and every interface it requires to a stand-in's bounds
    auto bound_stand_in(stand_in_info& info, sema::type& iface) -> void;
    // Checks a generic's body against its `where` bounds, keeping only the uses they don't allow
    auto check_bounded_body(generic_fn& g) -> void;
    // Queues a generic for its bounded-body check, once
    auto note_bounded_generic(generic_fn& g) -> void;
    // Queues a parameterized impl for its bounded-body check, once
    auto note_bounded_impl(const impl_entry& entry) -> void;
    // Checks each method a parameterized impl writes against the impl's `where` bounds
    auto check_bounded_impl(const impl_entry& entry) -> void;
    // The stand-in check of a parameterized impl's written methods
    [[nodiscard]] auto bounded_impl_methods(const impl_entry& entry) -> result<void>;
    // Bounds an impl's stand-ins by its `where` clause, and tells whether any is bounded
    [[nodiscard]] auto bound_impl_stand_ins(analyzer&                                   a,
                                            const impl_entry&                           entry,
                                            gsl::span<const gsl::not_null<sema::type*>> stand_ins,
                                            bool unbounded_dependent) -> result<bool>;
    // Analyzes a function's body into a GIR function nothing keeps, as a check's last step
    auto analyze_scratch(instance& fn) -> void;
    // Runs `check` speculatively, keeping only the uses of stand-ins their bounds don't allow
    auto run_bounded_check(const std::function<void()>& check) -> void;
    // Runs every queued bounded-body check, once nothing else is being analyzed
    auto check_bounded_generics() -> void;
    // Whether a bounded-body check is running
    [[nodiscard]] auto checking_bounds() const noexcept -> bool { return checking_bounds_ > 0; }
    // The call a check followed into a default wrapper, if it's inside one
    [[nodiscard]] auto check_site_here() const noexcept -> const stdx::option<check_site>& {
        return check_site_;
    }
    // Follows a call into a default wrapper, returning the site it replaced
    auto enter_check_site(stdx::option<check_site> site) -> stdx::option<check_site> {
        return std::exchange(check_site_, site);
    }
    [[nodiscard]] auto arena() noexcept -> ghoti::arena& { return arena_; }

    // `dyn` (dyn.cc)
    [[nodiscard]] auto interface_methods(const nominal& iface) -> std::vector<interface_method>;
    // Whether the interface's method `name` gives any parameter a default argument
    [[nodiscard]] auto method_has_defaults(const nominal& iface, std::string_view name) -> bool;
    // The interface's wrapper a call of `name` with `written` arguments goes to, else `name`
    [[nodiscard]] auto defaulted_method(const nominal& iface, std::string_view name, usize written)
        -> std::string;
    // The vtable of an impl's interface for its target, made and its methods requested on first use
    [[nodiscard]] auto vtable_for(impl_instance& applied) -> result<std::string_view>;
    // Whether `u` is the `builtin` module, whose interfaces the language may compute
    [[nodiscard]] auto is_builtin_unit(const unit& u) const -> bool;
    // The requirement indices from `iface` to the nearest interface declaring the method `name`
    [[nodiscard]] auto method_requirement_path(nominal& iface, std::string_view name)
        -> stdx::option<std::vector<usize>>;
    // The requirement indices from `iface` to the interface `wanted`
    [[nodiscard]] auto interface_requirement_path(nominal& iface, const sema::type& wanted)
        -> stdx::option<std::vector<usize>>;
    // Whether an interface declares associated types or constants
    [[nodiscard]] static auto declares_associated_items(const nominal& iface) -> bool;
    // Whether every associated item of an interface has a default
    [[nodiscard]] static auto defaults_every_associated_item(const nominal& iface) -> bool;
    // An associated item's value: the impl's own, else the interface's default
    [[nodiscard]] auto associated_value(const nominal&               iface,
                                        stdx::option<impl_instance&> applied,
                                        std::string_view             name,
                                        const source&                use) -> result<ip::index>;
    // The values a method's closure over the interface's associated items captures
    [[nodiscard]] auto associated_captures(const nominal&               iface,
                                           inst_id                      closure,
                                           stdx::option<impl_instance&> applied,
                                           const source& use) -> result<std::vector<ip::index>>;
    // The program's root module, whose list of vtables codegen lowers
    [[nodiscard]] auto root_source() -> mod::module_t&;

    // A member declaration of `n`, analyzed per instance when a comptime call created `n`
    [[nodiscard]] auto analyze_member(nominal& n, decl_id decl, const source& use)
        -> result<operand>;
    // An impl member declaration, analyzed once per target
    [[nodiscard]] auto analyze_impl_decl(impl_instance& applied, decl_id decl, const source& use)
        -> result<operand>;
    // What a function declared in `n`'s namespace sees of it
    [[nodiscard]] auto member_context_of(nominal& n) -> member_context;
    // A method's `self` type for its modifier, none for a modifier Sema doesn't implement yet
    [[nodiscard]] auto self_param_type(const member_context&        member,
                                       ast::type_modifier::modifier how)
        -> stdx::option<sema::type&>;

    // Generic functions (generics.cc)
    [[nodiscard]] auto is_generic(const unit& u, inst_id func) const -> bool;
    [[nodiscard]] auto
    declare_generic(const unit& u, decl_id decl, inst_id func, const member_context& member)
        -> result<operand>;
    // Whether a generic already has the instance a binding names
    [[nodiscard]] auto has_instance(const instance_key& key) const -> bool {
        return instances_by_key_.contains(key);
    }
    // The instance a binding names, created on first use
    [[nodiscard]] auto instance_for(generic_fn& g, generic_binding binding)
        -> result<gsl::not_null<instance*>>;
    // A type as a monomorph's symbol spells it
    [[nodiscard]] auto mangle_type(const sema::type& t) -> std::string;
    // A function's symbol, under its ctor instance's prefix when it has one
    [[nodiscard]] auto
    member_symbol(const unit& u, decl_id decl, inst_id func, const member_context& member)
        -> result<std::string>;

    // Reports a diagnostic at `src`, with the compile-time calls in progress as notes, and returns
    // the poison stop. An identical diagnostic already reported isn't repeated
    [[nodiscard]] auto report(const unit&                          u,
                              const source&                        src,
                              sema::error                          code,
                              std::string                          message,
                              const stdx::option<diagnostic_note>& note  = stdx::none,
                              std::vector<diagnostic_fix>          fixes = {}) -> stdx::err<stop>;
    // Reports a diagnostic lowering built for Sema to confirm, without stopping analysis
    auto               report_lowered(const unit& u, sema::diagnostic d) -> void;
    [[nodiscard]] auto indexing() const noexcept -> bool { return opts_.index; }
    // A number, a `bool` or a variant as it's written, none for anything else
    [[nodiscard]] auto shown_value(ip::index value) -> stdx::option<std::string>;
    // The name an interface in `m` writes beside the method whose signature is `signature`
    [[nodiscard]] auto interface_method_name(const mod::module_t& m, ast::node_id signature)
        -> stdx::option<ast::node_id>;
    // Records what field `index` of `type` defaults to, which a displayed value leaves out
    auto note_field_default(const sema::type& type, usize index, ip::index value) -> void {
        auto& known{field_defaults_[&type]};
        if (known.size() <= index) { known.resize(index + 1); }
        known[index] = value;
    }
    // Sizes the type declared at `name` once analysis ends, if its fields were resolved by then
    auto note_layout(mod::module_t& m, ast::node_id name, const sema::type& type) -> void {
        pending_layouts_.emplace_back(&m, name, &type);
    }
    // Sizes what a call of the generator declared at `name` gives once analysis ends
    auto note_future(mod::module_t& m, ast::node_id name, const generator_info& gen) -> void {
        pending_futures_.emplace_back(&m, name, &gen);
    }
    // A number no other body's analysis has, which says who typed an expression in the index
    [[nodiscard]] auto next_index_pass() noexcept -> u32 { return ++index_passes_; }
    // Whether names in `u` are recorded: a parent's module already holds its own
    [[nodiscard]] auto indexing(const unit& u) const noexcept -> bool {
        return opts_.index && owns(u);
    }
    // Whether `analyze_options::cancel` was set, which stops the analysis at its next declaration
    [[nodiscard]] auto cancelled() noexcept -> bool {
        if (!cancelled_ && opts_.cancel) {
            cancelled_ = opts_.cancel->load(std::memory_order_relaxed);
        }
        return cancelled_;
    }
    // `cancelled` for a compile-time evaluation, which reads the flag once every few thousand
    // instructions so a long one stops soon after an edit
    [[nodiscard]] auto evaluation_cancelled() noexcept -> bool {
        constexpr usize INTERVAL{4'096};
        return ++evaluated_ % INTERVAL == 0 ? cancelled() : cancelled_;
    }
    // Whether compile-time evaluation ran past `eval_limits::steps`, which it does once
    [[nodiscard]] auto over_step_limit() const noexcept -> bool {
        return limits_.steps && evaluated_ > *limits_.steps;
    }
    // Counts a heap block's bytes against `eval_limits::heap_bytes`, false when they don't fit
    [[nodiscard]] auto take_heap_bytes(u64 bytes) noexcept -> bool {
        if (limits_.heap_bytes &&
            bytes > *limits_.heap_bytes - std::min(heap_bytes_, *limits_.heap_bytes)) {
            return false;
        }
        heap_bytes_ += bytes;
        return true;
    }
    auto give_heap_bytes(u64 bytes) noexcept -> void {
        heap_bytes_ -= std::min(heap_bytes_, bytes);
    }
    // Whether going over the step limit was already reported, marking it reported
    [[nodiscard]] auto take_step_limit_report() noexcept -> bool {
        return !std::exchange(step_limit_reported_, true);
    }
    // Whether `u` is the program's root module, whose own items are kept whatever reaches them
    [[nodiscard]] auto is_root(const unit& u) const noexcept -> bool;
    // Whether one of the programs analyzed together holds both units, so their names can meet
    [[nodiscard]] auto share_program(const unit& a, const unit& b) -> bool;
    auto note_root_global(std::string name) -> void { root_globals_.emplace(std::move(name)); }
    auto note_modified_call(modified_call call) -> void { modified_calls_.emplace_back(call); }
    // Moves the root module's functions and globals first so pruning keeps them
    auto mark_root_items() -> void;
    // The function instance emitted under `symbol`
    [[nodiscard]] auto function_named(std::string_view symbol) -> stdx::option<instance&>;
    // `module.Type.name` for a function, as a failed check reports where it is
    [[nodiscard]] auto qualified_name(const instance& fn) const -> std::string;
    // `Type.name` for a member function and `name` for any other, as a call's errors name it
    [[nodiscard]] auto callee_name(const instance& fn) -> std::string_view;
    // Whether a `NOLINT` comment in `u` leaves out the warning `code` at `at`
    [[nodiscard]] auto suppressed(const unit& u, source_location at, sema::error code) -> bool;
    // A use of a deprecated name, a warning or an error by the deprecation policy, once a site
    auto report_deprecated(const unit& u, const source& src, std::string message) -> void;
    // A warning, reported once a site however often the code holding it is analyzed
    auto report_warning(const unit& u, const source& src, sema::error code, std::string message)
        -> void;
    // A `@compileLog` message, once a site and text however often the code holding it is analyzed
    auto report_log(const unit& u, const source& src, std::string message) -> void;

    [[nodiscard]] auto location_of(const unit& u, const source& src) const -> source_location;
    [[nodiscard]] auto span_of(const unit& u, const source& src) const -> source_span;
    // A note under `src` in `u`, as one pointing at an earlier declaration
    [[nodiscard]] auto located_note(const unit& u, const source& src, std::string text) const
        -> diagnostic_note {
        return {.text = std::move(text), .at = located_span{u.source->path, span_of(u, src)}};
    }

    // The GIR symbol of a module-level declaration, a function's or a global's
    [[nodiscard]] auto symbol_for(const unit& u, decl_id decl, const source& src, bool function)
        -> result<std::string>;
    // `name` declared in `owner`'s scope of `scope`, qualified when another scope shares it
    [[nodiscard]] auto        scoped_symbol(const unit&           scope,
                                            stdx::option<inst_id> owner,
                                            std::string_view      name) -> result<std::string>;
    [[nodiscard]] static auto linkage_of(const decl& d) noexcept -> gir::linkage;
    [[nodiscard]] static auto
    member_linkage(const unit& u, const decl& d, const member_context& member) -> gir::linkage;
    // The hidden read-only global holding a local `const`'s value, one for each value, so every
    // address into it names the same storage
    [[nodiscard]] auto local_constant_global(ip::index value, sema::type& type) -> std::string_view;
    // A fresh name for a hidden global holding a literal's folded value
    [[nodiscard]] auto literal_global_name(std::string_view kind) -> std::string {
        return fmt::format(".{}.{}", kind, literal_globals_++);
    }
    // The analysis state of a member of a type or applied impl, kept here when a parent sealed it
    [[nodiscard]] auto member_state(nominal& n, decl_id decl) -> decl_state&;
    [[nodiscard]] auto member_state(impl_instance& applied, decl_id decl) -> decl_state&;
    // Records that a declaration's value was given a GIR global
    auto note_storage(const unit& u, decl_id decl) -> void {
        decls_[u.index][std::to_underlying(decl)].has_storage = true;
    }
    [[nodiscard]] auto has_storage(const unit& u, decl_id decl) const -> bool {
        const auto [home, at]{home_of(u, decl)};
        return decls_[home->index][std::to_underlying(at)].has_storage;
    }
    [[nodiscard]] auto is_resolving(const unit& u, decl_id decl) const -> bool {
        const auto [home, at]{home_of(u, decl)};
        return decls_[home->index][std::to_underlying(at)].status == decl_status::IN_PROGRESS;
    }

    // Where a declaration is analyzed: in a revised module's old unit when it was written there
    [[nodiscard]] auto home_of(const unit& u, decl_id decl) const -> placed_decl;
    // Where a declaration is written now: in the unit revising `u`, when it still writes it
    [[nodiscard]] auto current_of(const unit& u, decl_id decl) const -> placed_decl;
    // Whether `u` is a module's new or old unit in this analysis
    [[nodiscard]] auto is_revised(const unit& u) const noexcept -> bool {
        return revision_of_.contains(u.index);
    }

    // Runs `fn` at compile time on interned arguments, memoized when the call is pure
    [[nodiscard]] auto
    call_comptime(const unit& caller, const source& src, instance& fn, std::vector<ip::index> args)
        -> result<operand>;
    [[nodiscard]] auto limits() noexcept -> eval_limits& { return limits_; }

    // Comptime memory
    [[nodiscard]] auto new_alloc(const comptime_alloc& alloc) -> comptime_place;
    [[nodiscard]] auto alloc_at(const comptime_place& p) -> comptime_alloc& {
        return allocs_[p.alloc];
    }
    [[nodiscard]] auto alloc_count() const noexcept -> u32 {
        return static_cast<u32>(allocs_.size());
    }
    // Ends the allocations from `base` on that don't last, once the analysis that made them ends
    auto release_allocs(u32 base) -> void;
    // The allocation an address names, none once it has ended
    [[nodiscard]] auto alloc_of(const ip::memory_value& memory) -> stdx::option<comptime_alloc&> {
        if (memory.alloc >= allocs_.size() || allocs_[memory.alloc].serial != memory.serial) {
            return stdx::none;
        }
        return allocs_[memory.alloc];
    }
    // Whether `value` holds an address in an allocation made from `base` on, which won't last
    [[nodiscard]] auto holds_memory_from(ip::index value, u32 base) -> bool;
    // Whether `value` holds an address in a `@comptimeAlloc` block
    [[nodiscard]] auto holds_heap_memory(ip::index value) -> bool;
    // The byte-addressed heap block a global was frozen from, by the global's symbol
    auto note_frozen_block(const std::string& symbol, u32 alloc) -> void {
        frozen_blocks_.insert_or_assign(symbol, alloc);
    }
    [[nodiscard]] auto frozen_block_of(const std::string& symbol) const -> stdx::option<u32> {
        const auto found{frozen_blocks_.find(symbol)};
        if (found == frozen_blocks_.end()) { return stdx::none; }
        return found->second;
    }
    // A store makes impure every call in progress that didn't make the allocation
    auto note_store(const comptime_place& p) -> void;
    // Reads a module-level `comptime let mut` (mutable later), preventing call memoization
    auto               note_read(const comptime_place& p) -> void;
    [[nodiscard]] auto next_frame() noexcept -> u32 { return next_frame_++; }
    // The runtime branches around the compile-time call in progress, in the body that made it
    [[nodiscard]] auto runtime_depth_base() const noexcept -> u32 { return runtime_depth_base_; }
    [[nodiscard]] auto runtime_depth_scope(u32 base) {
        return gsl::finally([this, outer = std::exchange(runtime_depth_base_, base)] {
            runtime_depth_base_ = outer;
        });
    }
    // Whether runtime code is being tried at compile time, outside a declaration it reached
    [[nodiscard]] auto speculating_runtime() const noexcept -> bool {
        return speculating_ > speculation_floor_;
    }
    // Whether a store to `p` would outlast the speculation in progress, which may be abandoned
    [[nodiscard]] auto outlasts_speculation(const comptime_place& p) const -> bool {
        const auto& alloc{allocs_[p.alloc]};
        return speculating_runtime() &&
               (p.alloc < speculation_allocs_ || (alloc.lasting && !alloc.heap));
    }
    // A declaration's own analysis until the guard ends, which no speculation around it undoes
    [[nodiscard]] auto declaration_scope() {
        return gsl::finally([this,
                             floor  = std::exchange(speculation_floor_, speculating_),
                             allocs = std::exchange(speculation_allocs_, alloc_count())] {
            speculation_floor_  = floor;
            speculation_allocs_ = allocs;
        });
    }

    // The struct, union or enum `inst` declares, created the first time the current comptime call
    // reaches it
    [[nodiscard]] auto declare_nominal(const unit&            u,
                                       inst_id                inst,
                                       sema::type_kind        kind,
                                       std::vector<ip::index> identity = {}) -> nominal&;
    // The values the backing integer of an enum with `n`'s variants may hold
    [[nodiscard]] auto
    enum_valid_range(const nominal& n, sema::type& underlying, bool non_exhaustive) const
        -> stdx::option<sema::valid_range>;
    // `n`'s variant values as the type keeps them, for what reads it without the analysis
    [[nodiscard]] auto enum_variant_values(const nominal& n) -> gsl::span<const u128>;
    // An enum with no declaration in any AST, its variants given here
    auto synthesize_enum(nominal&                                    n,
                         gsl::span<const std::string>                names,
                         std::vector<big_int>                        values,
                         sema::type&                                 underlying,
                         bool                                        non_exhaustive,
                         gsl::span<const gsl::not_null<sema::type*>> merged_from) -> void;
    // An `extern` function's declaration, called by its link name
    [[nodiscard]] auto declare_extern(const unit& u, decl_id decl, sema::type& type)
        -> result<operand>;
    auto synthesize_struct(nominal&                         n,
                           gsl::span<const synthetic_field> fields,
                           bool                             is_extern,
                           bool                             is_packed) -> void;
    auto synthesize_union(nominal&                         n,
                          gsl::span<const synthetic_field> fields,
                          synthetic_union                  shape) -> void;
    // `A || B`, one enum per pair of enums however many merges name it
    [[nodiscard]] auto merged_enum(const merge_key& key) -> stdx::option<sema::type&>;
    auto               remember_merge(const merge_key& key, sema::type& merged) -> void;
    [[nodiscard]] auto nominal_of(const sema::type& t) -> stdx::option<nominal&>;
    // The variant an interned enum value names, none for any other value
    [[nodiscard]] auto variant_name(ip::index value) -> stdx::option<std::string_view>;
    // A nominal's number, unique across modules, for its mangled name
    [[nodiscard]] static auto nominal_number(const sema::type& t) -> usize;
    // A copy of `name` that lives as long as the context
    [[nodiscard]] auto lasting_name(std::string_view name) -> std::string_view;
    // A copy of a field's markers that lives as long as the context
    [[nodiscard]] auto lasting_markers(gsl::span<const gsl::not_null<sema::type*>> markers)
        -> gsl::span<const gsl::not_null<sema::type*>>;
    // The nominal `inst` declared outside any comptime call, if it was declared yet
    [[nodiscard]] auto existing_nominal(const unit& u, inst_id inst) -> stdx::option<nominal&>;
    // Names an anonymous nominal type for the declaration that declared it
    auto name_nominal(sema::type& t, std::string_view name) -> void;
    // Resolves `t`'s fields the first time something needs them, detecting cycles
    [[nodiscard]] auto require_fields(const unit& u, const source& use, sema::type& t)
        -> result<void>;
    // Whether some type's fields are being resolved, which a slice field's element waits out
    [[nodiscard]] auto resolving_fields() const noexcept -> bool { return fields_depth_ != 0; }
    // Whether `t` is a struct, union or enum no declaration has named
    [[nodiscard]] auto is_anonymous(const sema::type& t) -> bool;

    // A declaration of the compiler's `builtin` module, analyzed the first time `use` needs it
    [[nodiscard]] auto prelude_decl(std::string_view name, const unit& user, const source& use)
        -> result<operand>;
    [[nodiscard]] auto prelude_function(std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<instance*>>;
    [[nodiscard]] auto prelude_type(std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<sema::type*>>;

    [[nodiscard]] auto speculate() -> speculation;
    // Whether a speculative attempt is in progress, which never builds a compile-time closure
    [[nodiscard]] auto speculating() const noexcept -> bool { return speculating_ > 0; }
    // Whether the evaluation stands in for code that runs later, so must answer as that would
    [[nodiscard]] auto folds_for_runtime() const noexcept -> bool { return folds_for_runtime_; }
    [[nodiscard]] auto folding_scope(bool for_runtime) {
        return gsl::finally([this, outer = std::exchange(folds_for_runtime_, for_runtime)] {
            folds_for_runtime_ = outer;
        });
    }
    // Every call in progress now has an answer only a compile-time call gets
    auto note_differs_at_runtime() -> void {
        for (auto& frame : calls_) { frame.differs_at_runtime = true; }
    }
    // Drops the value errors reported since `from`, which an arm that never runs can't have
    [[nodiscard]] auto diagnostic_count() const noexcept -> usize { return diagnostics_.size(); }
    // Every report made, a repeat of an earlier one included
    [[nodiscard]] auto report_count() const noexcept -> usize { return reports_; }
    // Every `@compileError` reached, which stops the function that reached it
    [[nodiscard]] auto compile_errors_reached() const noexcept -> usize {
        return compile_errors_reached_;
    }
    // Source the parser could not read was analyzed, so a value may be missing with no report
    auto               note_unreadable() noexcept -> void { unreadable_ = true; }
    [[nodiscard]] auto saw_unreadable() const noexcept -> bool { return unreadable_; }
    // The runtime bodies being analyzed, innermost last, whose instances' uses errors point to
    [[nodiscard]] auto enter_body(const instance& fn) {
        bodies_.emplace_back(&fn);
        return gsl::finally([this] { bodies_.pop_back(); });
    }
    auto drop_value_errors(usize from) -> bool;
    // Drops the diagnostics and runtime need recorded since `s`
    auto abandon(const speculation& s) -> void;

    // The `and` / `or` ops whose left side starts at `inst`, outermost first
    [[nodiscard]] auto bool_ops_starting_at(const unit& u, inst_id inst)
        -> gsl::span<const inst_id>;

    // Records where a comptime evaluation needed a runtime value and returns the deferred stop
    [[nodiscard]] auto needs_runtime(const unit& u, const source& src) -> stdx::err<stop>;
    // Forgets where an earlier eval needed a runtime value to prevent error misattribution
    auto forget_runtime_site() -> void { runtime_site_.reset(); }
    // Notes that the runtime need came through the immutable `let` named `name`
    auto note_runtime_let(const unit& u, std::string_view name, const source& init) -> void;
    // Reports the deferred need at `at`, or else at the operand that wasn't known
    [[nodiscard]] auto report_runtime_need(const unit&                 u,
                                           const stdx::option<source>& at,
                                           sema::error                 code,
                                           std::string                 message) -> stdx::err<stop>;

    // The early `break` that gave `decl` its value, noted on type errors where it is used
    auto               note_break_origin(const unit& u, decl_id decl, diagnostic_note note) -> void;
    [[nodiscard]] auto break_origin(const unit& u, decl_id decl) const
        -> stdx::option<diagnostic_note>;
    // Sets the hint type errors take, returning the one it replaces
    [[nodiscard]] auto swap_origin_hint(stdx::option<origin_hint> hint)
        -> stdx::option<origin_hint> {
        return std::exchange(origin_hint_, std::move(hint));
    }

  private:
    // The ctor an impl target calls, by declaration
    struct ctor_call {
        decl_id                    decl;
        gsl::not_null<const unit*> owner;
        gsl::span<const ref>       args;
        // One bit per argument written `xs...`, a pack spread
        gsl::span<const u32> pack_mask;
    };

    // The impl parameters a target binds so far, and whether it also fixes an argument
    struct impl_unification {
        std::vector<stdx::option<ip::index>> bound;
        bool                                 fixed{false};
    };

    struct runtime_site {
        gsl::not_null<const unit*>    u;
        source                        src;
        stdx::option<diagnostic_note> through_let{};
        // The program's innermost compile-time call into std, when std itself needed runtime
        stdx::option<std::pair<gsl::not_null<const unit*>, source>> entry{};
    };

    // A declared type whose fields wait for the types resolving theirs to finish
    struct pending_fields {
        gsl::not_null<const unit*> u;
        source                     use;
        gsl::not_null<sema::type*> type;
    };

    // A finished call's value, or none for one whose failure was already reported
    struct memo_entry {
        stdx::option<operand> value; // None for a call that failed
        bool                  differs_at_runtime;
    };

    // An impl's target and interface with a stand-in for each type parameter, which coherence
    // compares
    struct impl_pattern {
        gsl::not_null<const impl_entry*> entry;
        gsl::not_null<sema::type*>       target;
        gsl::not_null<sema::type*>       iface;
        type_set_t                       vars;
    };

    // What a sealed generic's value was given here: its type and the number it is spelled with
    struct generic_value_entry {
        gsl::not_null<sema::type*> type;
        u32                        id;
    };

    struct derived_requirement_entry {
        gsl::not_null<const impl_entry*> base;
        gsl::not_null<const sema::type*> required;
        gsl::not_null<impl_entry*>       entry;
    };

    // A parent's unit and the unit that revises it here, with each one's declarations in the other
    struct revision {
        gsl::not_null<const unit*>          before;
        gsl::not_null<const unit*>          after;
        gsl::not_null<const body_revision*> spec;
        mod::text_shift                     shift;
        std::vector<stdx::option<decl_id>>  home;
        std::vector<stdx::option<decl_id>>  current;
    };

    // The type declarations `finish_indexes` sizes
    struct pending_layout {
        gsl::not_null<mod::module_t*>    owner;
        ast::node_id                     name;
        gsl::not_null<const sema::type*> type;
    };

    // One interface's impls for a type, settled when that interface or a member of it is asked for
    struct impl_group {
        // None for the inherent impls, which every lookup settles
        stdx::option<sema::type&> interface;
        // The impls whose targets take the type, in the order they were registered
        std::vector<gsl::not_null<impl_instance*>> matched{};
        // The derives whose interfaces require this one, which give it when nothing else does
        std::vector<gsl::not_null<const impl_entry*>> derives{};
        // The impls that hold for the type, once settled
        std::vector<gsl::not_null<impl_instance*>> held{};
        bool                                       settling{false};
        bool                                       settled{false};
    };
    // A type's impls by interface, and how many impls there were to match then
    struct matched_impls {
        std::vector<impl_group> groups{};
        // Every matched impl in the order it was registered
        std::vector<gsl::not_null<impl_instance*>> order{};
        usize                                      among{0};
    };
    using impl_choice    = std::function<bool(const impl_group&)>;
    using impl_group_set = ankerl::unordered_dense::set<impl_group_key, impl_group_key_hash>;
    // The pairs of types still being unified, innermost last
    using pair_stack =
        std::vector<std::pair<gsl::not_null<const sema::type*>, gsl::not_null<const sema::type*>>>;
    using generator_map_t = ankerl::unordered_dense::map<gsl::not_null<const sema::type*>,
                                                         gsl::not_null<generator_info*>>;
    struct pending_future {
        gsl::not_null<mod::module_t*>        owner;
        ast::node_id                         name;
        gsl::not_null<const generator_info*> generator;
    };

  private:
    // Resolves the fields of each type declared while others resolved theirs
    auto resolve_pending_fields() -> void;
    // A copy of `fn` over the known `captures`, named for `named` and a value of `type`
    [[nodiscard]] auto comptime_copy(const instance&                fn,
                                     std::vector<ip::index>         captures,
                                     sema::type&                    type,
                                     gsl::span<const named_capture> named) -> result<ip::index>;
    // A declaration's value; `state_of` gets its analysis state after `setup` binds its namespace
    template <typename State, typename Setup>
    [[nodiscard]] auto
    resolve_decl(const unit& u, decl_id decl, const source& use, State&& state_of, Setup&& setup)
        -> result<operand>;
    // How `@typeName` names a type a ctor instance creates: `Box(u8)`
    [[nodiscard]] auto instance_display_name(const instance& call) -> std::string;
    // Whether a plain impl names a declaration whose value is still resolving
    [[nodiscard]] auto resolving_target(const impl_entry& entry) const -> bool;
    // Marks an impl that matches nothing, reported where it's written
    auto mark_broken(const impl_entry& entry) -> void {
        if (broken_impls_.insert(&entry).second) { broken_order_.emplace_back(&entry); }
    }
    // The impl's parameter values for `target`, none when the impl doesn't apply to it
    // `partial`, when given, takes what the target binds of an impl that needs an interface
    [[nodiscard]] auto impl_params_for(const impl_entry&                     entry,
                                       sema::type&                           target,
                                       stdx::option<sema::type&>             wanted  = {},
                                       std::vector<stdx::option<ip::index>>* partial = nullptr)
        -> result<stdx::option<std::vector<ip::index>>>;
    // Whether the interface `call` of an impl names `param`, directly or in a ctor call inside
    [[nodiscard]] auto pattern_mentions(const impl_entry& entry, inst_id call, inst_id param)
        -> result<bool>;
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
                                         sema::type&              target,
                                         impl_unification&        unified) -> result<bool>;
    // Matches an impl target written as a constructor or indirect type
    [[nodiscard]] auto unify_impl_shape(const impl_entry&        entry,
                                        gsl::span<const inst_id> params,
                                        inst_id                  shape,
                                        sema::type&              target,
                                        impl_unification&        unified) -> result<bool>;
    // The type an impl's value parameter declares
    [[nodiscard]] auto impl_param_type(const impl_entry& entry, inst_id param)
        -> result<gsl::not_null<sema::type*>>;
    // The interface an impl implements, with its parameters bound to `params` when it has any
    [[nodiscard]] auto impl_interface(const impl_entry&          entry,
                                      gsl::span<const ip::index> params = {})
        -> result<stdx::option<sema::type&>>;
    [[nodiscard]] auto impl_symbol_prefix(const impl_entry& entry, sema::type& target)
        -> std::string;
    // A symbol-safe spelling of a type with no declaration, its nominal parts by their prefixes
    [[nodiscard]] auto structural_symbol(const sema::type& t) -> std::string;
    // Binds an impl's parameters and target in the analyzer of one of its members
    auto enter_impl(impl_instance& applied, analyzer& a) -> void;
    // What an impl's member functions see of their target
    [[nodiscard]] auto impl_context(impl_instance& applied) -> member_context;
    // The interface's default method `name` instantiated for an impl's target
    [[nodiscard]] auto default_method(impl_instance& applied, std::string_view name)
        -> result<stdx::option<operand>>;
    // The declarations of every module, module-level type and impl that may claim each name
    [[nodiscard]] auto declared_names() -> result<gsl::not_null<scoped_names*>>;
    // Whether more than one declaration with storage carries `name`
    [[nodiscard]] auto collides(const std::string& name, bool function) -> result<bool>;
    // The number a qualified symbol names its declaring scope by: a module, type or impl
    [[nodiscard]] auto        scope_number(const unit& u, stdx::option<inst_id> owner) -> u32;
    [[nodiscard]] static auto declares_function(const unit& u, const decl& d) -> bool;
    // A template's name for its instances, numbered after the first same-named template
    [[nodiscard]] auto versioned_name(const generic_fn& g) -> std::string;
    // The type a declaration's value body declares outright, if any
    [[nodiscard]] static auto declared_nominal(const unit& u, const decl& d)
        -> stdx::option<inst_id>;
    // What tells a type a compile-time call creates apart from the same call's other instances
    [[nodiscard]] static auto call_identity(const comptime_frame& frame) -> std::vector<ip::index>;
    auto                      analyze_roots() -> void;
    // Orders the names this analysis indexed in each module of its own, the `builtin` one too
    auto finish_indexes() -> void;
    // Reports the unused names of each module this analysis owns, a library's left out
    auto report_unused() -> void;
    // Whether every by-value part of `type` had its fields resolved, so it can be sized
    [[nodiscard]] auto layout_settled(const sema::type& type) -> bool;
    // Analyzes the member declarations of a type a module-level declaration declared
    auto analyze_members(const unit& u, sema::type& owner) -> void;
    // The type a declaration's value body declares directly
    [[nodiscard]] auto declared_type(const unit&                   u,
                                     const stdx::option<body_ref>& body,
                                     const operand& value) -> stdx::option<sema::type&>;
    auto               drain_queue() -> void;
    // A module-level declaration a lazy build analyzes whether or not anything uses it
    [[nodiscard]] auto is_lazy_root(const unit& u, const decl& d) const -> bool;
    // Whether the target has the calling convention a function names
    [[nodiscard]] auto supports_callconv(ast::calling_convention conv) const -> bool;
    // The root module's `main`, or a test build's `test_runner`, which entry code errors point at
    [[nodiscard]] auto user_main_decl() const -> stdx::option<const decl&>;
    // Reports an executable's `main` that isn't `pub`
    auto check_main_visibility() -> void;
    // Reports each `@call` modifier its call can't honor
    auto               check_call_modifiers() -> void;
    auto               check_call_modifier(const modified_call& site) -> void;
    [[nodiscard]] auto analyze_body(instance& fn) -> result<void>;

    // Generators (generators.cc)
    // `Generator(frame, yields)` for a `gen fn` named `name`, whose frame `@resume` finds it by
    [[nodiscard]] auto make_generator(analyzer&        sig,
                                      const unit&      u,
                                      std::string_view name,
                                      sema::type&      yields,
                                      frame_kind       kind,
                                      const source& src) -> result<gsl::not_null<generator_info*>>;
    // Lets a generator's frame be measured before its body is otherwise analyzed
    auto settle_on_demand(instance& fn) -> void;
    // Lays out every generator's frame, analyzing the bodies nothing else did
    auto settle_frames() -> void;
    // Splits a `gen fn`'s body into its resume function, and makes `constructor` fill its frame
    [[nodiscard]] auto analyze_generator(instance& fn, gir::function& constructor) -> result<void>;
    // A declaration whose whole value is `@compileError(...)`, which fires where it is used
    [[nodiscard]] auto is_deferred_error(const unit& u, const decl& d) const -> bool;
    [[nodiscard]] auto deferred_error_message(const unit& u, const decl& d) const -> std::string;
    [[nodiscard]] auto root_values() -> root_value_map;
    // Notes naming the compile-time calls in progress, innermost first
    auto add_call_notes(sema::diagnostic& d) const -> void;
    // Makes a unit for `uir` in the arena, with its declarations unanalyzed
    auto add_unit(mod::module_t& source, const module_t& uir, bool late = false) -> const unit&;
    // True if `a` and `b` unify, binding stand-ins in `vars` and treating others as rigid
    [[nodiscard]] auto
    unify_patterns(sema::type& a, sema::type& b, const type_set_t& vars, var_vec_t& bound) -> bool;
    [[nodiscard]] auto unify_patterns(sema::type&       a,
                                      sema::type&       b,
                                      const type_set_t& vars,
                                      var_vec_t&        bound,
                                      pair_stack&       open) -> bool;
    // Lines `revised`'s units up with their old ones. False when one doesn't fit
    [[nodiscard]] auto add_revision(const body_revision& revised) -> bool;
    // Analyzes the changed bodies of `rev` as the functions the parent made of them
    auto               analyze_revision(const revision& rev) -> void;
    [[nodiscard]] auto revision_of(const unit& u) const -> stdx::option<const revision&> {
        const auto found{revision_of_.find(u.index)};
        if (found == revision_of_.end()) { return stdx::none; }
        return revisions_[found->second];
    }
    // Matches every impl to `target` without asking any `where` clause
    [[nodiscard]] auto match_impls(sema::type& target) -> result<gsl::not_null<matched_impls*>>;
    // The impls of one group that hold for `target`, most specific only
    [[nodiscard]] auto settle_impls(sema::type& target, impl_group& group)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // The impls that hold among the groups `chosen` picks, in the order they were registered
    [[nodiscard]] auto chosen_impls(sema::type& target, const impl_choice& chosen)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // Whether a group's impls or its interface could give a member `name`
    [[nodiscard]] auto group_names(const impl_group& group, std::string_view name) -> bool;
    // Ends what the frame running now allocated, once its body has ended
    auto end_frame_allocs() -> void;
    // Whether `u` is std's or the prelude's, rather than the program's own
    [[nodiscard]] auto is_library_unit(const unit& u) const -> bool;
    // Ends every compile-time frame still suspended, once nothing can resume it
    auto tear_down_frames() -> void;

  private:
    ghoti::arena                            arena_;
    sema::context&                          ctx_;
    const program&                          prog_;
    analyze_options                         opts_;
    std::vector<gsl::not_null<const unit*>> units_; // Must be stable for safe mid-analysis work
    std::vector<std::vector<decl_state>>    decls_;
    // Instances and nominals are referenced by address, so the arena keeps them in place
    std::vector<gsl::not_null<instance*>> instances_;
    generator_map_t                       generators_;
    std::vector<local_fn>                 local_fns_;
    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>, gsl::not_null<instance*>>
        closure_bodies_;
    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>, gsl::not_null<generic_fn*>>
                   closure_generics_;
    function_names const_functions_;
    function_names plain_functions_;
    u32            local_count_{0};
    u32            speculating_{0};
    // The allocations made before the innermost speculation began
    u32  speculation_allocs_{0};
    u32  speculation_floor_{0};
    u32  runtime_depth_base_{0};
    bool folds_for_runtime_{false};
    // Declarations that failed while speculating, resolved again if their errors are abandoned
    std::vector<std::function<decl_state&()>>              failed_decls_;
    ankerl::unordered_dense::map<u32, std::array<f128, 4>> literal_digits_;
    std::string                                            pending_skip_;
    std::vector<gsl::not_null<generic_fn*>>                generics_;
    std::vector<gsl::not_null<impl_entry*>>                impls_;
    ankerl::unordered_dense::map<impl_key, stdx::option<impl_instance&>, impl_key_hash>
        impl_instances_;
    // A scalar constant's text as hover shows it, by the value
    ankerl::unordered_dense::map<ip::index, std::string> shown_values_;
    // Impls matched to a target, which hold there only once `impl_instances_` says so
    ankerl::unordered_dense::map<impl_key, stdx::option<impl_instance&>, impl_key_hash>
        impl_matches_;
    // A type's impls as last matched in full
    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>, gsl::not_null<matched_impls*>>
        matched_impls_;
    // Each interface's method and associated item names
    ankerl::unordered_dense::map<gsl::not_null<const nominal*>, std::vector<std::string_view>>
        interface_names_;
    // The targets of the impls being matched right now, whose lists are short of them until then
    std::vector<gsl::not_null<const sema::type*>> matching_targets_;
    // How often an impl was passed over because its target was still resolving
    usize unresolved_impls_{0};
    // Impls whose parameters a target leaves to the interface asked for, by target
    ankerl::unordered_dense::set<impl_key, impl_key_hash> interface_bound_;
    // Pairs of impls of one interface where the first covers a subset of the second's types
    ankerl::unordered_dense::set<std::pair<const impl_entry*, const impl_entry*>> specific_over_;
    // Pairs of impls already reported as overlapping, which a use doesn't report again
    ankerl::unordered_dense::set<std::pair<const impl_entry*, const impl_entry*>> overlapping_;
    ankerl::unordered_dense::map<instance_key, gsl::not_null<instance*>, instance_key_hash>
                                                                        instances_by_key_;
    ankerl::unordered_dense::map<std::string, gsl::not_null<instance*>> instances_by_symbol_;
    std::vector<gsl::not_null<instance*>>                               queue_;
    gir::module_t                                                       gir_;
    sema::diagnostics                                                   diagnostics_;
    sema::diagnostics                                                   warnings_;
    sema::diagnostics                                                   logs_;
    ankerl::unordered_dense::set<std::string>                           root_globals_;
    bool                                                                cancelled_{false};
    usize                                                               evaluated_{0};
    u32                                                                 ptr_bits_;
    std::vector<comptime_alloc>                                         allocs_;
    u64                                                                 next_alloc_{0};
    // Per declaration being resolved, whether it is a value's initializer rather than a block
    std::vector<bool>           initializers_;
    std::vector<comptime_frame> calls_;
    // Every compile-time frame made, by id, and the one whose body runs now
    std::vector<stdx::box<continuation>> continuations_;
    stdx::option<u32>                    running_frame_;
    // How many of them haven't finished, which `@setEvalFrameLimit` caps
    usize live_frames_{0};
    // The generic instances whose return types are being read, innermost last
    std::vector<instance_key> return_types_;
    // How many of `calls_` began outside the declaration being resolved
    usize                                                             call_floor_{0};
    ankerl::unordered_dense::map<memo_key, memo_entry, memo_key_hash> memo_;
    eval_limits                                                       limits_;
    // Each module's `NOLINT` comments, read the first time one of its warnings is reported
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, sema::suppressions>
         suppressions_;
    bool step_limit_reported_{false};
    // The bytes `@comptimeAlloc` blocks not yet freed hold
    u64                                                heap_bytes_{0};
    ankerl::unordered_dense::map<std::string, u32>     frozen_blocks_;
    stdx::option<runtime_site>                         runtime_site_;
    ankerl::unordered_dense::map<u64, diagnostic_note> break_origins_;
    stdx::option<origin_hint>                          origin_hint_;
    u32                                                next_frame_{0};
    u32                                                index_passes_{0};
    // Per module, each interface method's name by the index of its signature's node
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>,
                                 ankerl::unordered_dense::map<usize, ast::node_id>>
                                interface_method_names_;
    std::vector<pending_layout> pending_layouts_;
    std::vector<pending_future> pending_futures_;
    // Per struct type, the folded default of each field analysis evaluated one for
    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>,
                                 std::vector<stdx::option<ip::index>>>
                                                         field_defaults_;
    u32                                                  literal_globals_{0};
    ankerl::unordered_dense::map<ip::index, std::string> local_constant_globals_;
    std::vector<gsl::not_null<nominal*>>                 nominals_;
    // How many nominals earlier analyses of the context declared, which this one's follow
    u64 nominal_base_{0};
    ankerl::unordered_dense::map<merge_key, gsl::not_null<sema::type*>, merge_key_hash> merges_;
    ankerl::unordered_dense::map<nominal_key, u32, nominal_key_hash> nominal_ids_;
    // How many of one call's types a declaration made, by the call's symbol and the declaration
    ankerl::unordered_dense::map<std::string, u32> call_type_counts_;
    // The `builtin` module, lowered here since the program's modules don't import it
    u32                   vtables_{0};
    stdx::option<lowered> prelude_;
    stdx::option<u32>     prelude_unit_;
    // Per math function, the unit of its kernel file once loaded
    std::array<stdx::option<u32>, magic_enum::enum_count<math_function>()> kernel_units_{};
    // Per unit, the `and` / `or` ops by the first inst of their left side, built on first use
    std::vector<stdx::option<ankerl::unordered_dense::map<inst_id, std::vector<inst_id>>>>
        bool_starts_;
    // Each GIR symbol a declaration claimed, with the unit and declaration that claimed it
    ankerl::unordered_dense::map<std::string, std::pair<u32, decl_id>> symbols_;
    // Each name an `export("...")` gives the linker, with the declaration that gave it
    ankerl::unordered_dense::map<std::string, std::pair<u32, decl_id>> exported_names_;
    stdx::option<scoped_names>                                         declared_names_;
    // Whether `declared_names_` holds this analysis's own names, and how far it has scanned
    bool                                   names_scanned_{false};
    usize                                  names_units_{0};
    usize                                  names_impls_{0};
    ankerl::unordered_dense::map<u64, u32> scope_numbers_;
    // The declarations whose symbols are being chosen, innermost last
    std::vector<std::pair<u32, decl_id>> naming_;
    ankerl::unordered_dense::map<std::string, std::vector<std::pair<u32, inst_id>>>
                                 generic_versions_;
    std::vector<function_export> exports_;
    // Per unit, the `program::roots` that reach it in ascending order, built on first use
    stdx::option<std::vector<std::vector<u32>>> root_reach_;
    std::vector<modified_call>                  modified_calls_;
    // Each type's interfaces whose impls were checked, its inherent impls apart
    impl_group_set checked_impls_;
    ankerl::unordered_dense::map<gsl::not_null<const nominal*>, std::vector<interface_requirement>>
                                           requirements_;
    std::vector<derived_requirement_entry> derived_requirements_;
    // Each stand-in's knowledge, by its id
    std::vector<stand_in_info> stand_ins_;
    u32                        checking_bounds_{0};
    stdx::option<check_site>   check_site_;
    std::vector<stand_in_fact> stand_in_facts_;
    // Generics waiting for their bounded-body check, and every one ever queued
    std::vector<gsl::not_null<generic_fn*>>                        bounded_pending_;
    ankerl::unordered_dense::set<gsl::not_null<const generic_fn*>> bounded_seen_;
    std::vector<gsl::not_null<const impl_entry*>>                  bounded_impls_;
    ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> bounded_impls_seen_;
    // The targets each written derive matched, whether or not their fields could take it
    ankerl::unordered_dense::set<impl_key, impl_key_hash> derived_matches_;
    // Impls whose target failed or lacks shape (match no type) in discovery order, for rollback
    ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> broken_impls_;
    std::vector<gsl::not_null<const impl_entry*>>                  broken_order_;
    usize                                                          reports_{0};
    usize                                                          compile_errors_reached_{0};
    bool                                                           unreadable_{false};
    std::vector<gsl::not_null<const instance*>>                    bodies_;
    u32                                                            tests_{0};
    u32                                                            anonymous_tests_{0};
    // Each type whose impls were applied for a member lookup
    type_set_t scanned_impls_;
    // How many aggregates' fields are resolving inside one another
    usize fields_depth_{0};
    // Types declared while fields resolved, which may hold the resolving ones by value
    std::vector<pending_fields> pending_fields_;

    // Layering
    stdx::option<const compilation&> parent_;
    bool                             frozen_{false};
    // How many units and impls came from the parent
    u32   inherited_units_{0};
    usize inherited_impls_{0};
    // Each type a parent checked the impls of, which is checked again only for what is new here
    impl_group_set inherited_checks_;
    // The patterns of every impl coherence has compared
    std::vector<impl_pattern> impl_patterns_;
    // Sealed functions whose bodies this analysis was asked for, and those it then ran
    ankerl::unordered_dense::set<gsl::not_null<const instance*>> requested_sealed_;
    ankerl::unordered_dense::set<gsl::not_null<const instance*>> analyzed_sealed_;
    // The members of sealed types and applied impls first analyzed here, by owner and declaration
    ankerl::unordered_dense::map<std::pair<uptr, decl_id>, decl_state> sealed_members_;
    // The default methods of sealed applied impls first instantiated here, by method index
    ankerl::unordered_dense::map<std::pair<gsl::not_null<const impl_instance*>, u32>, operand>
                                                                                   sealed_defaults_;
    ankerl::unordered_dense::map<gsl::not_null<const impl_instance*>, std::string> sealed_vtables_;
    ankerl::unordered_dense::map<gsl::not_null<const generic_fn*>, generic_growth> sealed_growth_;
    ankerl::unordered_dense::map<gsl::not_null<const generic_fn*>, generic_value_entry>
        sealed_values_;
    // Each module's functions that ran at compile time, here or in a parent
    comptime_reads        comptime_read_;
    std::vector<revision> revisions_;
    // By the index of either unit
    ankerl::unordered_dense::map<u32, usize> revision_of_;
    bool                                     misfit_{false};
};

} // namespace ghoti::sema::analysis
