#pragma once

#include <algorithm>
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
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/id.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/text_shift.hh"
#include "sema/analysis/comptime.hh"
#include "sema/analysis/continuation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "sema/suppressions.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/float_math.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class analyzer;

namespace comp {

class bounded_bodies;
class calls;
class conformance;
class decls;
class default_args;
class drops;
class dyn;
class entry;
class frames;
class generators;
class generics;
class conversions;
class impls;
class left_out;
class members;
class races;
class modules;
class region_slots;
class revisions;
struct signature_regions;
enum class hidden_borrow : u8;
struct region_slot;
class synthesized;

} // namespace comp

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
        usize        reports;
        usize        logs;
        usize        memo;
        usize        failed_decls;
        usize        failed_types;
        usize        broken_impls;
        usize        failed_checks;
        bool         runtime_site;
        bool         step_limit_reported;
        u32          outer_allocs;
        compilation& owner;

        speculation(compilation& comp) noexcept;
        ~speculation();
        MAKE_PINNED(speculation);
    };

    // How much was reported before an arm that never runs, whose value errors are dropped
    struct report_mark {
        usize diagnostics;
        usize reports;
        bool  step_limit_reported;
    };

    // What one `@compiles` or `@compileErrors` block changed, put back once it is answered
    struct probe {
        // The allocations that predate the block, whose contents it may not keep changed
        u32 allocs;
        // How many globals and vtables the program held before the block, which keeps what it makes
        usize globals;
        usize vtables;
        // The bodies the block reached, and how many of them have been analyzed
        std::vector<gsl::not_null<instance*>> reached{};
        usize                                 taken{0};
        // The bodies analyzed into a module nothing keeps, which real code analyzes again
        std::vector<gsl::not_null<instance*>> analyzed{};
        // Compile-time memory as it was before the block first wrote it
        std::vector<std::pair<u32, comptime_alloc>> written{};
        // The types whose fields failed to resolve, which their next use resolves again
        std::vector<gsl::not_null<nominal*>> failed_types{};
    };

    // A note for the type errors reported at one place, not those of what is analyzed on the way
    struct origin_hint {
        diagnostic_note                     note;
        gsl::not_null<const mod::module_t*> origin;
        source_span                         span;
    };

    using type_set_t = ankerl::unordered_dense::set<gsl::not_null<const types::type*>>;
    using var_vec_t =
        std::vector<std::pair<gsl::not_null<const types::type*>, gsl::not_null<types::type*>>>;
    // A unit with one of its declarations
    using placed_decl = std::pair<gsl::not_null<const unit*>, decl_id>;

    using function_names = ankerl::unordered_dense::map<std::string, gsl::not_null<instance*>>;

  public:
    compilation(sema::context& ctx, const program& prog, analyze_options opts);
    // An analysis layered over the frozen `parent`: it starts from everything the parent found,
    // adds `prog`'s modules as its own units, and leaves what the parent made unwritten
    compilation(sema::context&     ctx,
                const program&     prog,
                analyze_options    opts,
                const compilation& parent);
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

    // Puts the function's body on the work queue
    auto request_body(instance& fn) -> void;
    // Requests the bodies of the functions in `value` that so far only a probe reached
    auto reach_again(const operand& value) -> void;
    auto reach_again(std::string_view symbol) -> void;
    // Whether calls to `fn` run only at compile time, since its signature holds types
    [[nodiscard]] auto settle_comptime_only(instance& fn, const unit& u, const source& use)
        -> result<bool>;
    // The function a runtime body declared for `inst`, if it already did
    [[nodiscard]] auto local_function_of(const unit&                    u,
                                         inst_id                        inst,
                                         gsl::not_null<const instance*> enclosing,
                                         gsl::span<const ip::index>     captures)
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
    [[nodiscard]] auto closure_body(const types::type& type) -> stdx::option<instance&>;
    // A function's value at compile time, a copy of it with `captures` folded in
    [[nodiscard]] auto comptime_function(const instance&                fn,
                                         gsl::span<const named_capture> captures)
        -> result<ip::index>;
    // A closure's value at compile time as a function, a copy of its body over the known `env`
    [[nodiscard]] auto closure_function(const instance& body, ip::index env) -> result<ip::index>;
    // Leaves a just-declared function's body off the queue until a runtime use needs it
    auto defer_body(instance& fn) -> void;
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
    [[nodiscard]] auto closure_generic(const types::type& type) -> stdx::option<generic_fn&>;
    // The type a generic function's value has, a function type holding what it captures
    [[nodiscard]] auto generic_value_type(generic_fn& g) -> result<gsl::not_null<types::type*>>;
    // A generic that captures nothing as a compile-time value, which a closure may capture
    [[nodiscard]] auto generic_value(generic_fn& g) -> result<ip::index>;
    // The generic a compile-time value from `generic_value` names
    [[nodiscard]] auto known_generic(ip::index value) -> stdx::option<generic_fn&>;
    // A fresh function type of `signature` that `g`'s values have
    [[nodiscard]] auto new_generic_value(generic_fn& g, types::type& signature) -> types::type&;
    // `signature` taking an environment of `env_type` by `&mut` first
    [[nodiscard]] auto with_environment(types::type& signature, types::type& env_type)
        -> types::type&;
    // The type of `fn`'s GIR function, which takes the caller's location last when it is tracked
    [[nodiscard]] auto gir_type(const instance& fn) -> result<gsl::not_null<types::type*>>;
    // `fn_type` called the C way when it names no convention of its own, as a C symbol is
    [[nodiscard]] auto c_side(types::type& fn_type) -> types::type&;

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
    // Analyzes a body whose return type is inferred now, since a caller needs that type
    [[nodiscard]] auto infer_return(instance& fn, const unit& caller, const source& use)
        -> result<void>;
    // Declares the function `decl`'s `func` value creates, leaving its body for the queue
    [[nodiscard]] auto
    declare_function(const unit& u, decl_id decl, inst_id func, const member_context& member = {})
        -> result<operand>;
    // What `@export` and `export` declarations export, the latter by symbol as (unit, declaration)
    [[nodiscard]] auto exports() const noexcept -> gsl::span<const function_export> {
        return exports_;
    }
    [[nodiscard]] auto exported_names() const noexcept -> const auto& { return exported_names_; }
    [[nodiscard]] auto unit_at(u32 index) const -> const unit& { return *units_[index]; }
    // The program's root module and its entry code, when it is attached
    [[nodiscard]] auto root_unit() const -> const unit&;
    [[nodiscard]] auto units() const noexcept {
        return units_ | std::views::transform(
                            [](gsl::not_null<const unit*> u) -> const unit& { return *u; });
    }
    // A compile-time argument as a call would write it, a struct naming only its changed fields
    [[nodiscard]] auto display_value(ip::index value) -> std::string;

    // The math kernel `name`, like `sin_f64`, which folds its builtin as compiler_rt computes it
    [[nodiscard]] auto
    math_kernel(math_function function, std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<instance*>>;
    // Whether a compile-time call is running
    [[nodiscard]] auto in_comptime_call() const noexcept -> bool { return !calls_.empty(); }

    // A compile-time frame of the `gen fn` or `async fn` instance `fn` called with `args`
    [[nodiscard]] auto
    make_frame(instance& fn, std::vector<ip::index> args, const unit& caller, const source& src)
        -> result<u32>;
    // The frame whose body runs now, none for the analysis's own evaluation
    [[nodiscard]] auto running_frame() const noexcept -> stdx::option<u32> {
        return running_frame_;
    }
    // Starts reading `g`'s attributes, unless one of them is what is asking
    [[nodiscard]] auto enter_attributes(const generic_fn& g) -> bool {
        return reading_attributes_.insert(&g).second;
    }
    auto leave_attributes(const generic_fn& g) -> void { reading_attributes_.erase(&g); }
    // Starts reading the return type of the instance `key` names, which may call the generic again
    [[nodiscard]] auto enter_return_type(const instance_key& key, const unit& u, const source& src)
        -> result<void>;
    auto               leave_return_type() -> void { return_types_.pop_back(); }
    [[nodiscard]] auto comptime_read() const noexcept -> const comptime_reads& {
        return comptime_read_;
    }
    // Analyzes the body of `fn` now, for a caller that needs what it finds. False when it can't be
    [[nodiscard]] auto settle_body(instance& fn) -> bool {
        // Only a body the program has is emitted, which a check of a generic's bounds isn't
        const bool queued{fn.queued || requested_sealed_.contains(&fn)};
        const bool reached{probing() && std::ranges::contains(probes_.back().reached,
                                                              gsl::not_null<instance*>{&fn})};
        const bool wanted{checking_bounds_ == 0 && (probing() ? reached : queued)};
        if (!wanted || fn.comptime_only) { return body_analyzed(fn); }
        if (!body_analyzed(fn)) { DISCARD(analyze_body(fn)); }
        return true;
    }
    // What the body of `fn` was found to do with borrows, once it was analyzed
    [[nodiscard]] auto borrows_of(const instance& fn) const -> stdx::option<const body_borrows&> {
        if (const auto here{sealed_borrows_.find(&fn)}; here != sealed_borrows_.end()) {
            return here->second;
        }
        return fn.borrows ? stdx::option<const body_borrows&>{*fn.borrows} : stdx::none;
    }
    auto set_borrows(instance& fn, body_borrows found) -> void {
        if (fn.sealed) {
            sealed_borrows_.insert_or_assign(&fn, std::move(found));
        } else {
            fn.borrows.emplace(std::move(found));
        }
    }
    // The calls of bodies that weren't known in full where they were made
    [[nodiscard]] auto crossing_calls() noexcept -> std::vector<crossing_call>& {
        return crossing_calls_;
    }
    [[nodiscard]] auto open_body_count() const noexcept -> usize { return open_bodies_.size(); }
    // Whether the body of `fn` is being analyzed, as it is where it calls itself
    [[nodiscard]] auto in_body_of(const instance& fn) const -> bool {
        return open_bodies_.contains(&fn);
    }
    [[nodiscard]] auto is_prelude(const unit& u) const noexcept -> bool {
        return prelude_unit_ && u.index == *prelude_unit_;
    }
    [[nodiscard]] auto prelude_unit() const noexcept -> stdx::option<const unit&> {
        if (!prelude_unit_) { return stdx::none; }
        return *units_[*prelude_unit_];
    }
    // The prelude, or its source file analyzed as a module of its own, as an editor opens it
    [[nodiscard]] auto is_prelude_source(const unit& u) const -> bool {
        return is_prelude(u) || u.is_prelude_file;
    }

    // Every impl whose target is `target`, applied to it
    [[nodiscard]] auto impls_of(types::type& target)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;
    // `target`'s impls of `iface` alone, which leaves its other interfaces' impls unsettled
    [[nodiscard]] auto impls_of(types::type& target, types::type& iface)
        -> result<std::vector<gsl::not_null<impl_instance*>>>;

    // Whether `more` covers fewer types than `less`, so it's the impl a type both name takes
    [[nodiscard]] auto more_specific(const impl_entry& more, const impl_entry& less) const -> bool;
    // Why `a` and `b` were taken never to apply to one type, when their bounds showed it
    [[nodiscard]] auto disjoint_proof_of(const impl_entry& a, const impl_entry& b) const
        -> stdx::option<const disjoint_proof&> {
        const auto found{disjoint_impls_.find({&a, &b})};
        if (found == disjoint_impls_.end()) { return stdx::none; }
        return found->second;
    }

    // Whether a bounded-body check is running
    [[nodiscard]] auto checking_bounds() const noexcept -> bool { return checking_bounds_ > 0; }
    // Takes what a stand-in is asked for as given until the guard ends
    [[nodiscard]] auto requirement_scope() {
        ++reading_requirements_;
        return gsl::finally([this] { --reading_requirements_; });
    }
    [[nodiscard]] auto reading_requirements() const noexcept -> bool {
        return reading_requirements_ > 0;
    }
    // The prelude's generic function that drops a value of any type, noted by the first drop
    [[nodiscard]] auto is_drop_function(const generic_fn& g) const noexcept -> bool {
        return drop_function_.raw() == &g;
    }
    auto note_drop_function(generic_fn& g) noexcept -> void { drop_function_.emplace(g); }
    // Its instance that drops a value of `type`, once something does
    [[nodiscard]] auto dropped_by(const types::type& type) -> stdx::option<instance&> {
        const auto found{drop_instances_.find(ctx_.pool.value_type(type))};
        return found == drop_instances_.end() ? stdx::none
                                              : stdx::option<instance&>{*found->second};
    }
    auto note_dropped_by(types::type& type, instance& fn) -> void {
        drop_instances_.insert_or_assign(ctx_.pool.value_type(type), &fn);
    }
    // Whether a branch a check can't decide has its arms indexed here, which no call it makes does
    [[nodiscard]] auto indexes_branches() const noexcept -> bool {
        return checking_bounds() && calls_.size() <= checked_calls_;
    }
    // Counts the next compile-time call as the type constructor a check runs
    [[nodiscard]] auto constructor_scope() {
        return gsl::finally([this, outer = std::exchange(checked_calls_, calls_.size() + 1)] {
            checked_calls_ = outer;
        });
    }
    // The call a check followed into a default helper, if it's inside one
    [[nodiscard]] auto check_site_here() const noexcept -> const stdx::option<check_site>& {
        return check_site_;
    }
    // Follows a call into a default helper, returning the site it replaced
    auto enter_check_site(const stdx::option<check_site>& site) -> stdx::option<check_site> {
        return std::exchange(check_site_, site);
    }
    [[nodiscard]] auto arena() noexcept -> ghoti::arena& { return arena_; }

    // Whether a generic already has the instance a binding names
    [[nodiscard]] auto has_instance(const instance_key& key) const -> bool {
        return instances_by_key_.contains(key);
    }

    // Reports a diagnostic at `src`, with the compile-time calls in progress as notes, and returns
    // the poison stop. An identical diagnostic already reported isn't repeated
    [[nodiscard]] auto report(const unit&                          u,
                              const source&                        src,
                              sema::error                          code,
                              std::string                          message,
                              const stdx::option<diagnostic_note>& note  = stdx::none,
                              std::vector<diagnostic_fix>          fixes = {}) -> stdx::err<stop>;
    // The same with any number of notes
    [[nodiscard]] auto report_noted(const unit&                  u,
                                    const source&                src,
                                    sema::error                  code,
                                    std::string                  message,
                                    std::vector<diagnostic_note> notes,
                                    std::vector<diagnostic_fix>  fixes) -> stdx::err<stop>;
    // Where functions were given to another thread
    struct crossing {
        gsl::not_null<const unit*>            owner;
        source                                at;
        std::vector<gsl::not_null<instance*>> functions;
    };
    // Checks that wait for every body they follow
    struct late_checks {
        std::vector<given_function> given;
        std::vector<crossing>       crossings;
    };
    // Starts a block's own late checks, handing back those of what is around it
    [[nodiscard]] auto set_aside_checks() -> late_checks {
        return {std::exchange(given_functions_, {}), std::exchange(crossings_, {})};
    }
    auto finish_checks(late_checks outer) -> void;
    // The errors so far, for a caller explaining further those its own work caused
    [[nodiscard]] auto reported() noexcept -> sema::diagnostics& { return diagnostics_; }
    // Reports a diagnostic lowering built for Sema to confirm, without stopping analysis
    auto               report_lowered(const unit& u, sema::diagnostic d) -> void;
    [[nodiscard]] auto indexing() const noexcept -> bool { return opts_.index; }
    // A number, a `bool` or a variant as it's written, none for anything else
    [[nodiscard]] auto shown_value(ip::index value) -> stdx::option<std::string>;
    // The name an interface in `m` writes beside the method whose signature is `signature`
    [[nodiscard]] auto interface_method_name(const mod::module_t& m, ast::node_id signature)
        -> stdx::option<ast::node_id>;
    // Records what field `index` of `type` defaults to, which a displayed value leaves out
    auto note_field_default(const types::type& type, usize index, ip::index value) -> void {
        auto& known{field_defaults_[&type]};
        if (known.size() <= index) { known.resize(index + 1); }
        known[index] = value;
    }
    // Reads each default of the struct `type`, as a value's name leaves out those it equals
    auto read_field_defaults(types::type& type) -> void;
    // Sizes the type declared at `name` once analysis ends, if its fields were resolved by then
    auto note_layout(mod::module_t& m, ast::node_id name, const types::type& type) -> void {
        pending_layouts_.emplace_back(&m, name, &type);
    }
    // Sizes what a call of the generator declared at `name` gives once analysis ends
    auto note_future(mod::module_t& m, ast::node_id name, const generator_info& gen) -> void {
        pending_futures_.emplace_back(&m, name, &gen);
    }
    // Whether every by-value part of `type` had its fields resolved, so it can be sized
    [[nodiscard]] auto layout_settled(const types::type& type) -> bool;
    // A number no other body's analysis has, which says who typed an expression in the index
    [[nodiscard]] auto next_index_pass() noexcept -> u32 { return ++index_passes_; }
    // Whether names in `u` are recorded: a parent's module already holds its own
    [[nodiscard]] auto indexing(const unit& u) const noexcept -> bool {
        return opts_.index && owns(u);
    }
    [[nodiscard]] auto indexes() const noexcept -> bool { return opts_.index; }
    // Notes what the function named at `name` in `u` borrows from, which `u`'s index holds if ours
    auto note_borrows(const unit& u, ast::node_id name, std::string shown) -> void;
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
    [[nodiscard]] static auto qualified_name(const instance& fn) -> std::string;
    // `Type.name` for a member function and `name` for any other, as a call's errors name it
    [[nodiscard]] auto callee_name(const instance& fn) -> std::string_view;
    // Whether a `NOLINT` comment in `u` leaves out the warning `code` at `at`
    [[nodiscard]] auto suppressed(const unit& u, source_location at, sema::error code) -> bool;
    // A use of a deprecated name, a warning or an error by the deprecation policy, once a site
    auto report_deprecated(const unit& u, const source& src, std::string message) -> void;
    // A warning, reported once a site however often the code holding it is analyzed
    auto report_warning(const unit&                  u,
                        const source&                src,
                        sema::error                  code,
                        std::string                  message,
                        std::vector<diagnostic_note> notes = {},
                        std::vector<diagnostic_fix>  fixes = {}) -> void;
    // An error about what is borrowed, which any number of notes may explain, once a place
    auto report_borrow(const unit&                  u,
                       const source&                src,
                       sema::error                  code,
                       std::string                  message,
                       std::vector<diagnostic_note> notes = {},
                       std::vector<diagnostic_fix>  fixes = {}) -> void;
    // A `@compileLog` message, once a site and text however often the code holding it is analyzed
    auto report_log(const unit& u, const source& src, std::string message) -> void;

    [[nodiscard]] static auto location_of(const unit& u, const source& src) -> source_location;
    [[nodiscard]] static auto span_of(const unit& u, const source& src) -> source_span;
    // A note under `src` in `u`, as one pointing at an earlier declaration
    [[nodiscard]] static auto located_note(const unit& u, const source& src, std::string text)
        -> diagnostic_note {
        return {.text = std::move(text), .at = located_span{u.source->path, span_of(u, src)}};
    }

    // The hidden read-only global holding a local `const`'s value, one for each value, so every
    // address into it names the same storage
    [[nodiscard]] auto local_constant_global(ip::index value, types::type& type)
        -> std::string_view;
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

    // The globals in progress whose written types are being read for their addresses
    [[nodiscard]] auto early_types() noexcept -> std::vector<std::pair<u32, decl_id>>& {
        return early_types_;
    }

    // Where a declaration is analyzed: in a revised module's old unit when it was written there
    [[nodiscard]] auto home_of(const unit& u, decl_id decl) const -> placed_decl;
    // Whether `u` is a module's new or old unit in this analysis
    [[nodiscard]] auto is_revised(const unit& u) const noexcept -> bool {
        return revision_of_.contains(u.index);
    }

    // Runs `fn` at compile time on interned arguments, memoized when the call is pure
    [[nodiscard]] auto
    call_comptime(const unit& caller, const source& src, instance& fn, std::vector<ip::index> args)
        -> result<operand>;
    [[nodiscard]] auto limits() noexcept -> eval_limits& { return limits_; }
    // How many `comptime` defaults are being evaluated, each for a call of the one before
    [[nodiscard]] auto default_depth() noexcept -> usize& { return default_depth_; }
    // How many generic calls are reading their parameters' types, each for one of the one before
    [[nodiscard]] auto binding_depth() noexcept -> usize& { return binding_depth_; }
    // Whether that went too deep, until the first of them is done
    [[nodiscard]] auto binding_overflowed() noexcept -> bool& { return binding_overflowed_; }
    // How much of the last `@compileError` is the name of the function it is in
    [[nodiscard]] auto compile_error_prefix() noexcept -> usize& { return compile_error_prefix_; }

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
    // The program reads its tests as a `tests_type`
    auto note_test_table(types::type& tests_type) noexcept -> void {
        test_table_.emplace(tests_type);
    }
    // The allocation an address names, none once it has ended
    [[nodiscard]] auto alloc_of(const ip::memory_value& memory) -> stdx::option<comptime_alloc&> {
        if (memory.alloc >= allocs_.size() || allocs_[memory.alloc].serial != memory.serial) {
            return stdx::none;
        }
        return allocs_[memory.alloc];
    }
    // Whether `value` holds an address in an allocation made from `base` on, which won't last
    [[nodiscard]] auto holds_memory_from(ip::index value, u32 base) -> bool;
    // Whether `call` is given something, or something made of it, that a check doesn't know
    [[nodiscard]] auto over_unknown(const memo_key& call) -> bool;
    // Whether the compile-time call being run was given nothing that a check doesn't know
    [[nodiscard]] auto in_known_call() -> bool;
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
                                       types::type_kind       kind,
                                       std::vector<ip::index> identity = {}) -> nominal&;
    [[nodiscard]] auto nominal_of(const types::type& t) -> stdx::option<nominal&>;
    // `bounds` in force within `outer`, which is itself the scope when there are none to add
    [[nodiscard]] auto bounds_within(stdx::option<const bound_scope&> outer,
                                     std::vector<held_bound>          bounds)
        -> stdx::option<const bound_scope&>;
    // The variant an interned enum value names, none for any other value
    [[nodiscard]] auto variant_name(ip::index value) -> stdx::option<std::string_view>;
    // A nominal's number, unique across modules, for its mangled name
    [[nodiscard]] static auto nominal_number(const types::type& t) -> usize;
    // A copy of `name` that lives as long as the context
    [[nodiscard]] auto lasting_name(std::string_view name) -> std::string_view;
    // A copy of a field's markers that lives as long as the context
    [[nodiscard]] auto lasting_markers(gsl::span<const gsl::not_null<types::type*>> markers)
        -> gsl::span<const gsl::not_null<types::type*>>;
    // The nominal `inst` declared outside any comptime call, if it was declared yet
    [[nodiscard]] auto existing_nominal(const unit& u, inst_id inst) -> stdx::option<nominal&>;
    // Names an anonymous nominal type for the declaration that declared it
    auto name_nominal(types::type& t, std::string_view name) -> void;
    // Resolves `t`'s fields the first time something needs them, detecting cycles
    [[nodiscard]] auto require_fields(const unit& u, const source& use, types::type& t)
        -> result<void>;
    // Whether `t` is a struct with a `mut` field or holds one by value, resolving what it holds
    [[nodiscard]] auto holds_mutable_field(const unit& u, const source& use, types::type& t)
        -> result<bool>;
    // Whether some type's fields are being resolved, which a slice field's element waits out
    [[nodiscard]] auto resolving_fields() const noexcept -> bool { return fields_depth_ != 0; }
    // Whether `t` is a struct, union or enum no declaration has named
    [[nodiscard]] auto is_anonymous(const types::type& t) -> bool;

    // A declaration of the compiler's `builtin` module, analyzed the first time `use` needs it
    [[nodiscard]] auto prelude_decl(std::string_view name, const unit& user, const source& use)
        -> result<operand>;
    [[nodiscard]] auto prelude_function(std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<instance*>>;
    [[nodiscard]] auto prelude_type(std::string_view name, const unit& user, const source& use)
        -> result<gsl::not_null<types::type*>>;

    [[nodiscard]] auto speculate() -> speculation;
    // Whether a `@compiles` or `@compileErrors` block is being analyzed
    [[nodiscard]] auto probing() const noexcept -> bool { return !probes_.empty(); }
    // Starts a probe, which lasts until the guard ends and puts back what the block changed
    [[nodiscard]] auto probe_scope() {
        begin_probe();
        return gsl::finally([this] { end_probe(); });
    }
    // Whether compile time only looks ahead to where a value is used, which looks no further
    [[nodiscard]] auto looking_ahead() const noexcept -> bool { return looking_ahead_; }
    [[nodiscard]] auto look_ahead() {
        looking_ahead_ = true;
        return gsl::finally([this] { looking_ahead_ = false; });
    }
    // Analyzes each body the innermost probe reached, and those they reach in turn
    auto analyze_probed_bodies() -> void;
    // Keeps what `alloc` holds for each probe it predates, before a store changes it
    auto note_probe_write(u32 alloc) -> void;
    // The errors reported since `s` began, in the order they were reported
    [[nodiscard]] auto errors_since(const speculation& s) const -> std::vector<sema::error>;
    // Drops the warnings reported since there were `from` of them
    auto               drop_warnings(usize from) -> void { DISCARD(warnings_.split_off(from)); }
    [[nodiscard]] auto warning_count() const noexcept -> usize { return warnings_.size(); }
    // Whether a speculative attempt is in progress, which never builds a compile-time closure
    [[nodiscard]] auto speculating() const noexcept -> bool { return speculating_ > 0; }
    // Whether an error reported now may be dropped, by a speculation or a probe that ends
    [[nodiscard]] auto drops_errors() const noexcept -> bool { return speculating() || probing(); }
    [[nodiscard]] auto speculations() const noexcept -> u32 { return speculating_; }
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
    [[nodiscard]] auto diagnostic_count() const noexcept -> usize { return diagnostics_.size(); }
    // Takes back what was reported since `s`, giving the text of a `@compileError` if that is all
    [[nodiscard]] auto take_compile_error(const speculation& s) -> stdx::option<std::string>;
    // Adds to the last error, which was reported since there were `before` of them
    auto note_last_error(usize before, diagnostic_note note) -> void {
        if (diagnostics_.size() <= before) { return; }
        auto last{diagnostics_.split_off(diagnostics_.size() - 1)[0]};
        last.with_note(std::move(note.text), std::move(note.at));
        diagnostics_.emplace_back(std::move(last));
    }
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
    [[nodiscard]] auto mark_reports() const noexcept -> report_mark {
        return {.diagnostics         = diagnostics_.size(),
                .reports             = reports_,
                .step_limit_reported = step_limit_reported_};
    }
    // Whether an error reported since `from` stays one even in an arm that never runs
    [[nodiscard]] auto keeps_error_since(const report_mark& from) const -> bool;
    // Drops the value errors reported since `from`, which an arm that never runs can't have
    auto drop_value_errors(const report_mark& from) -> bool;
    // Whether `code` is reported at `src` by a diagnostic with no note reading `unless_noted`
    [[nodiscard]] auto reported_at(const unit&      u,
                                   const source&    src,
                                   sema::error      code,
                                   std::string_view unless_noted) const -> bool;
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
        // What a method's closure captures, by which its signature names the impl's parameters
        std::vector<stdx::option<inst_id>> captured{};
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
        gsl::not_null<const unit*>  u;
        source                      use;
        gsl::not_null<types::type*> type;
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
        gsl::not_null<types::type*>      target;
        gsl::not_null<types::type*>      iface;
        type_set_t                       vars;
    };

    // What a sealed generic's value was given here: its type and the number it is spelled with
    struct generic_value_entry {
        gsl::not_null<types::type*> type;
        u32                         id;
    };

    struct derived_requirement_entry {
        gsl::not_null<const impl_entry*>  base;
        gsl::not_null<const types::type*> required;
        gsl::not_null<impl_entry*>        entry;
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

    // A method an impl writes, and its target's own of that name, still to compare
    struct method_twin {
        gsl::not_null<impl_instance*> applied;
        body_method                   own;
    };

    // The type declarations `finish_indexes` sizes
    struct pending_layout {
        gsl::not_null<mod::module_t*>     owner;
        ast::node_id                      name;
        gsl::not_null<const types::type*> type;
    };

    // One interface's impls for a type, settled when that interface or a member of it is asked for
    struct impl_group {
        // None for the inherent impls, which every lookup settles
        stdx::option<types::type&> interface;
        // The impls whose targets take the type, in the order they were registered
        std::vector<gsl::not_null<impl_instance*>> matched{};
        // The derives whose interfaces require this one, which give it when nothing else does
        std::vector<gsl::not_null<const impl_entry*>> derives{};
        // The impls that hold for the type, once settled
        std::vector<gsl::not_null<impl_instance*>> held{};
        // The negative impl that holds for the type, by which it never implements the interface
        stdx::option<impl_instance&> denied{};
        bool                         settling{false};
        bool                         settled{false};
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
    using pair_stack = std::vector<
        std::pair<gsl::not_null<const types::type*>, gsl::not_null<const types::type*>>>;
    using generator_map_t = ankerl::unordered_dense::map<gsl::not_null<const types::type*>,
                                                         gsl::not_null<generator_info*>>;
    struct pending_future {
        gsl::not_null<mod::module_t*>        owner;
        ast::node_id                         name;
        gsl::not_null<const generator_info*> generator;
    };

    // What an impl names that no type it is matched against changes, read once
    struct impl_names {
        // The only type that an impl with no parameters is for
        stdx::option<types::type&> target{};
        stdx::option<types::type&> interface{};
    };

  private:
    auto begin_probe() -> void;
    // Puts back what the innermost probe changed, and ends it
    auto end_probe() -> void;
    // Gives a body to each function named by what a probe made and kept code now refers to
    auto settle_probe_leftovers() -> void;
    // Gives a body to each function called from one that a probe left, as a frame's is
    auto settle_probed_calls() -> void;
    // Resolves the fields of each type declared while others resolved theirs
    auto resolve_pending_fields() -> void;
    // A copy of `fn` over the known `captures`, named for `named` and a value of `type`
    [[nodiscard]] auto comptime_copy(const instance&                fn,
                                     std::vector<ip::index>         captures,
                                     types::type&                   type,
                                     gsl::span<const named_capture> named) -> result<ip::index>;
    // How `@typeName` names a type a ctor instance creates: `Box(u8)`
    [[nodiscard]] auto instance_display_name(const instance& call) -> std::string;
    // Marks an impl that matches nothing, reported where it's written
    auto mark_broken(const impl_entry& entry) -> void {
        if (broken_impls_.insert(&entry).second) { broken_order_.emplace_back(&entry); }
    }
    // The declarations of every module, module-level type and impl that may claim each name
    [[nodiscard]] auto        declared_names() -> result<gsl::not_null<scoped_names*>>;
    [[nodiscard]] static auto declares_function(const unit& u, const decl& d) -> bool;
    // What tells a type a compile-time call creates apart from the same call's other instances
    [[nodiscard]] static auto call_identity(const comptime_frame& frame) -> std::vector<ip::index>;
    auto                      analyze_roots() -> void;
    // Orders the names this analysis indexed in each module of its own, the `builtin` one too
    auto finish_indexes() -> void;
    // Reports the unused names of each module this analysis owns, a library's left out
    auto report_unused() -> void;
    // Warns of each library import that hides a folder beside its file
    auto report_hidden_modules() -> void;
    auto drain_queue() -> void;
    // A module-level declaration a lazy build analyzes whether or not anything uses it
    [[nodiscard]] auto is_lazy_root(const unit& u, const decl& d) const -> bool;
    // The root module's `main`, or a test build's `test_runner`, which entry code errors point at
    [[nodiscard]] auto user_main_decl() const -> stdx::option<const decl&>;
    // Reports an executable's `main` that isn't `pub`
    auto               check_main_visibility() -> void;
    [[nodiscard]] auto analyze_body(instance& fn) -> result<void>;

    // Lays out every generator's frame, analyzing the bodies nothing else did
    auto settle_frames() -> void;
    // A declaration whose whole value is `@compileError(...)`, which fires where it is used
    [[nodiscard]] static auto is_deferred_error(const unit& u, const decl& d) -> bool;
    [[nodiscard]] static auto deferred_error_message(const unit& u, const decl& d) -> std::string;
    [[nodiscard]] auto        root_values() -> root_value_map;
    // Notes naming the compile-time calls in progress, innermost first
    auto add_call_notes(sema::diagnostic& d) const -> void;
    // Makes a unit for `uir` in the arena, with its declarations unanalyzed
    auto add_unit(mod::module_t& source, const module_t& uir, bool late = false) -> const unit&;
    [[nodiscard]] auto revision_of(const unit& u) const -> stdx::option<const revision&> {
        const auto found{revision_of_.find(u.index)};
        if (found == revision_of_.end()) { return stdx::none; }
        return revisions_[found->second];
    }
    // Whether `u` is std's or the prelude's, rather than the program's own
    [[nodiscard]] auto is_library_unit(const unit& u) const -> bool;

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
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, gsl::not_null<instance*>>
        closure_bodies_;
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, gsl::not_null<generic_fn*>>
                   closure_generics_;
    function_names const_functions_;
    function_names plain_functions_;
    u32            local_count_{0};
    u32            speculating_{0};
    // The probes in progress, innermost last
    std::vector<probe> probes_;
    // The globals and vtables made in a probe, whose functions only the probe has analyzed
    ankerl::unordered_dense::set<std::string_view> probe_made_;
    // The functions only probes have analyzed, by symbol, which each new use analyzes again
    function_names probe_reached_;
    // The allocations made before the innermost speculation began
    u32  speculation_allocs_{0};
    u32  speculation_floor_{0};
    u32  runtime_depth_base_{0};
    bool folds_for_runtime_{false};
    // Declarations that failed while speculating, resolved again if their errors are abandoned
    std::vector<std::function<decl_state&()>> failed_decls_;
    // And types whose fields failed then
    std::vector<gsl::not_null<nominal*>>                   failed_types_;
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
    ankerl::unordered_dense::map<gsl::not_null<const impl_entry*>, impl_names> impl_names_;
    // A type's impls as last matched in full
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, gsl::not_null<matched_impls*>>
        matched_impls_;
    // Each interface's method and associated item names
    ankerl::unordered_dense::map<gsl::not_null<const nominal*>, std::vector<std::string_view>>
        interface_names_;
    // The prelude's function that drops a value of any type, once something was dropped
    stdx::option<generic_fn&> drop_function_;
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, gsl::not_null<instance*>>
        drop_instances_;
    // The impls of `Drop` among the first `drop_impls_seen_` impls
    std::vector<gsl::not_null<const impl_entry*>> drop_impls_;
    usize                                         drop_impls_seen_{0};
    // Whether each type asked about so far has something to drop
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, bool> needs_drop_;
    // Whether a condition for `@[must_release]` was met while still being evaluated itself
    bool release_cycle_{false};
    // The targets of the impls being matched right now, whose lists are short of them until then
    std::vector<gsl::not_null<const types::type*>> matching_targets_;
    // How many impls are being read right now, each to tell whether the one before applies
    usize applying_depth_{0};
    bool  applying_overflowed_{false};
    // How often an impl was passed over because its target was still resolving
    usize unresolved_impls_{0};
    // Impls whose parameters a target leaves to the interface asked for, by target
    ankerl::unordered_dense::set<impl_key, impl_key_hash> interface_bound_;
    // The impls among them, in the order they were met
    std::vector<gsl::not_null<const impl_entry*>> bound_entries_;
    // Whether each type asked about becomes each other
    ankerl::unordered_dense::
        map<std::pair<gsl::not_null<const types::type*>, gsl::not_null<const types::type*>>, bool>
            coercions_;
    // What each generic called with leading arguments left out returns
    ankerl::unordered_dense::map<gsl::not_null<const generic_fn*>, gsl::not_null<result_shape*>>
        result_shapes_;
    // Pairs of impls of one interface where the first covers a subset of the second's types
    ankerl::unordered_dense::set<std::pair<const impl_entry*, const impl_entry*>> specific_over_;
    // Pairs of impls already reported as overlapping, which a use doesn't report again
    ankerl::unordered_dense::set<std::pair<const impl_entry*, const impl_entry*>> overlapping_;
    // Pairs of impls whose patterns meet and whose bounds no type can meet together, with why
    ankerl::unordered_dense::map<std::pair<const impl_entry*, const impl_entry*>, disjoint_proof>
        disjoint_impls_;
    ankerl::unordered_dense::map<instance_key, gsl::not_null<instance*>, instance_key_hash>
                                                                        instances_by_key_;
    ankerl::unordered_dense::map<std::string, gsl::not_null<instance*>> instances_by_symbol_;
    // The functions that run the defaults a call leaves off, by their target
    ankerl::unordered_dense::map<gsl::not_null<const instance*>,
                                 std::vector<gsl::not_null<instance*>>>
                                              default_helpers_;
    std::vector<gsl::not_null<instance*>>     queue_;
    gir::module_t                             gir_;
    sema::diagnostics                         diagnostics_;
    sema::diagnostics                         warnings_;
    sema::diagnostics                         logs_;
    ankerl::unordered_dense::set<std::string> root_globals_;
    bool                                      cancelled_{false};
    usize                                     evaluated_{0};
    u32                                       ptr_bits_;
    std::vector<comptime_alloc>               allocs_;
    u64                                       next_alloc_{0};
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
    // The generics whose attributes are being read, and the derives whose interfaces are
    ankerl::unordered_dense::set<gsl::not_null<const generic_fn*>> reading_attributes_;
    ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> reading_derives_;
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
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>,
                                 std::vector<stdx::option<ip::index>>>
        field_defaults_;
    // The structs whose every default was read for a name to leave it out
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> defaults_read_;
    u32                                                             literal_globals_{0};
    ankerl::unordered_dense::map<ip::index, std::string>            local_constant_globals_;
    std::vector<gsl::not_null<nominal*>>                            nominals_;
    // How many nominals earlier analyses of the context declared, which this one's follow
    u64 nominal_base_{0};
    ankerl::unordered_dense::map<merge_key, gsl::not_null<types::type*>, merge_key_hash> merges_;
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
    // The type of what `@testFunctions()` gives, once a program asks for it
    stdx::option<types::type&> test_table_;
    // Each type's interfaces whose impls were checked, its inherent impls apart
    impl_group_set checked_impls_;
    // The ones a trial check reported on, in order, and those whose errors it then dropped
    std::vector<impl_group_key> failed_checks_;
    impl_group_set              dropped_checks_;
    ankerl::unordered_dense::map<gsl::not_null<const nominal*>, std::vector<interface_requirement>>
                                           requirements_;
    std::vector<derived_requirement_entry> derived_requirements_;
    // The derives each nested or local type carries, made when its impls are first asked for
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>,
                                 std::vector<gsl::not_null<const impl_entry*>>>
        own_derives_;
    // Each stand-in's knowledge by its id
    std::vector<gsl::not_null<stand_in_info*>> stand_ins_;
    u32                                        checking_bounds_{0};
    // The literals whose bodies are being checked, outermost first
    std::vector<std::pair<gsl::not_null<const unit*>, inst_id>> bodies_in_check_;
    std::vector<std::pair<u32, decl_id>>                        early_types_;
    u32                                                         reading_requirements_{0};
    // How many compile-time calls deep a check still indexes branches, one inside a constructor
    usize                      checked_calls_{0};
    stdx::option<check_site>   check_site_;
    std::vector<stand_in_fact> stand_in_facts_;
    // Whether an evaluation only looks ahead to where a value is used
    bool looking_ahead_{false};
    // Every bound the running check added to a stand-in, oldest first
    std::vector<bound_undo> bound_log_;
    // Generics waiting for their bounded-body check, and every one ever queued
    std::vector<gsl::not_null<generic_fn*>>                        bounded_pending_;
    ankerl::unordered_dense::set<gsl::not_null<const generic_fn*>> bounded_seen_;
    std::vector<gsl::not_null<const impl_entry*>>                  bounded_impls_;
    ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> bounded_impls_seen_;
    // Each part of a type that borrows or owns memory, once all that the type holds is known
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>,
                                 gsl::not_null<const std::vector<comp::region_slot>*>>
        type_slots_;
    // Whether the slots being listed may gain some yet, and how many types are being worked out
    bool open_slots_{false};
    u32  slots_depth_{0};
    // Whether each struct or union met so far borrows in a field that names no region
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, comp::hidden_borrow>
        unnamed_borrows_;
    // What each one does with each region it declares, as bits: read, written, allocated from
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, std::vector<u8>> region_uses_;
    // Whether each one owns memory, by a `'self` of its own or of what it holds
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, bool> memory_owners_;
    // Whether the fields of each one say which of its type arguments they hold
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, bool> told_apart_;
    // Each called function's regions, worked out once
    ankerl::unordered_dense::map<gsl::not_null<const instance*>,
                                 gsl::not_null<const comp::signature_regions*>>
        signatures_;
    // The same that tell alike type arguments apart, null for those with none
    ankerl::unordered_dense::map<gsl::not_null<const instance*>, const comp::signature_regions*>
        apart_signatures_;
    // The methods whose comparison waits for the end of the analysis
    std::vector<method_twin> twins_;
    // Functions whose own bodies decide whether they fit where they were given
    std::vector<given_function> given_functions_;
    // Where functions were given to another thread, for `comp::races` to follow
    std::vector<crossing> crossings_;
    // The targets each written derive matched, whether or not their fields could take it
    ankerl::unordered_dense::set<impl_key, impl_key_hash> derived_matches_;
    // Impls whose target failed or lacks shape (match no type) in discovery order, for rollback
    ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> broken_impls_;
    std::vector<gsl::not_null<const impl_entry*>>                  broken_order_;
    usize                                                          reports_{0};
    usize                                                          compile_errors_reached_{0};
    usize                                                          default_depth_{0};
    usize                                                          binding_depth_{0};
    bool                                                           binding_overflowed_{false};
    usize                                                          compile_error_prefix_{0};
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
    ankerl::unordered_dense::set<gsl::not_null<const instance*>>               requested_sealed_;
    ankerl::unordered_dense::set<gsl::not_null<const instance*>>               analyzed_sealed_;
    ankerl::unordered_dense::map<gsl::not_null<const instance*>, body_borrows> sealed_borrows_;
    // The functions whose bodies are being analyzed, one inside another
    ankerl::unordered_dense::set<gsl::not_null<const instance*>> open_bodies_;
    std::vector<crossing_call>                                   crossing_calls_;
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

    friend class comp::bounded_bodies;
    friend class comp::calls;
    friend class comp::conformance;
    friend class comp::decls;
    friend class comp::default_args;
    friend class comp::drops;
    friend class comp::dyn;
    friend class comp::entry;
    friend class comp::frames;
    friend class comp::generators;
    friend class comp::generics;
    friend class comp::conversions;
    friend class comp::impls;
    friend class comp::left_out;
    friend class comp::members;
    friend class comp::races;
    friend class comp::region_slots;
    friend class comp::modules;
    friend class comp::revisions;
    friend class comp::synthesized;
};

} // namespace ghoti::sema::analysis
