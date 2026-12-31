#pragma once

#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/instruction.hh"

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/pattern.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Drops values where they go out of scope, each behind a branch the move check settles
class drops {
  public:
    // A value that must be released by hand, where it is let go of
    struct let_go {
        source               made;   // what it is bound to or made by
        std::string_view     name{}; // the local that holds it, if one does
        stdx::option<source> exit{}; // what leaves its scope
        bool                 is_overwritten{false};
        bool                 is_captured{false}; // by value, by a closure
        // Whether nothing else takes or releases it, so a `defer` could
        bool never_released{false};
        // The part of the local it is, as `.a.b`
        std::string part{};
    };

  public:
    explicit drops(analyzer& a) noexcept : a_{a} {}

    // Drops the locals an exit leaves, last declared first
    [[nodiscard]] auto analyze_drops(inst_id inst) -> result<operand>;
    // Begins the temporaries of the statement or condition at `inst`
    [[nodiscard]] auto begin_temps(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_drop_temps(inst_id inst) -> result<operand>;
    // Drops the temporaries `made`, last made first, where the instruction `by` ends them
    [[nodiscard]] auto drop_made(std::vector<inst_id> made, inst_id by, const source& src)
        -> result<void>;
    // Drops what an arm left of the value its construct tests
    [[nodiscard]] auto analyze_drop_subject(inst_id inst) -> result<operand>;
    // Keeps what `body[at]` made where a drop finds it, when something may leave before it is used
    [[nodiscard]] auto keep_unused(gsl::span<const inst_id> body, usize at, operand value)
        -> result<operand>;
    // Remembers that the temporary `inst` lives in `slot`, which something borrows
    [[nodiscard]] auto keep_borrowed(inst_id inst, place& slot) -> result<void>;
    // Drops what an assignment at `inst` is about to write over
    [[nodiscard]] auto drop_replaced(inst_id inst, const place& slot) -> result<void>;
    // Whether `inst` holds what it is given only until its own type is known
    [[nodiscard]] auto passes_on(inst_id inst) const -> bool;
    // The instructions `values` are built from, through literals still waiting for a type
    [[nodiscard]] auto parts_of(gsl::span<const ref> values) const -> std::vector<inst_id>;
    // Whether `local` is what a destructuring takes apart
    [[nodiscard]] auto is_taken_apart(inst_id local) const -> bool;
    // Drops the local `_ = x` names
    [[nodiscard]] auto drop_discarded(inst_id inst) -> result<void>;
    // Drops what the closure `value` refers to captured by value, giving whether it is one
    [[nodiscard]] auto drop_captures(const operand& value, const source& src) -> result<bool>;
    // Whether `fn` takes an argument by value that has something to drop
    [[nodiscard]] auto owns_arguments(const instance& fn) -> result<bool>;

    // Gives what an immutable binding holds memory to be dropped in, when it has something to drop
    [[nodiscard]] auto own_known(const operand& value) -> result<operand>;
    // Leaves out of a destructuring's hidden local what `let` just took from it
    [[nodiscard]] auto take_apart_known(inst_id let) -> result<void>;
    // The same for each name an arm's pattern binds
    [[nodiscard]] auto own_captures(gsl::span<const inst_id> pattern) -> result<void>;
    // Forgets the temporaries `inst` takes, before it runs or once its call has said how
    [[nodiscard]] auto take_known(inst_id inst, bool called) -> result<void>;
    // Reads what leaves with `value` out of the locals about to be dropped, and leaves it out there
    [[nodiscard]] auto keep_known(ref value) -> result<void>;
    // Leaves the local `named` holding nothing, if it has something to drop
    [[nodiscard]] auto leave_known(ref named) -> result<void>;
    // Drops what `taken` leaves of the compile-time value at `at`, then leaves nothing there
    [[nodiscard]] auto drop_known(const comptime_place&            at,
                                  std::vector<analyzer::part_path> taken,
                                  const source&                    src,
                                  stdx::option<inst_id> local = stdx::none) -> result<void>;
    [[nodiscard]] auto vacate(const comptime_place& at, const source& src) -> result<void>;
    // Drops what a compile-time assignment at `inst` writes over
    [[nodiscard]] auto replace_known(inst_id inst, const comptime_place& at, const operand& value)
        -> result<void>;
    // Whether the code is only asked for a type, which takes nothing
    [[nodiscard]] auto only_asks() const -> bool;
    // Whether `inst` makes a value of its own, rather than naming one that lives somewhere
    [[nodiscard]] auto makes_own(inst_id inst) const -> bool;
    // Whether what `inst` made is a type, which nothing drops
    [[nodiscard]] auto names_type(inst_id inst) const -> bool;
    // Whether `inst` takes the value `r` it is given, rather than only borrowing or reading it
    [[nodiscard]] auto takes(inst_id inst, ref r) const -> bool;
    // The parts `node` captures by value that have something to drop
    [[nodiscard]] auto captured_parts(const pattern::node& node)
        -> result<std::vector<analyzer::part_path>>;
    // Calls the function that drops a value of `slot`'s type where it is
    [[nodiscard]] auto call_drop(const place& slot, const source& src) -> result<void>;
    // The same for the items of the array in `slot` from `first` on
    [[nodiscard]] auto drop_items_from(const place& slot, gir::value first, const source& src)
        -> result<void>;
    // Leaves the array `iterable` without the item at `at`, which a compile-time `for` gave away
    [[nodiscard]] auto give_known_item(ref iterable, const types::type& item, usize at)
        -> result<void>;
    // Whether a `for` over `iterable` gives its items away, as it does those of a temporary array
    [[nodiscard]] auto gives_items(ref iterable, const types::type& item) const -> bool;
    // Drops the item an iterator gave a turn that never ran
    [[nodiscard]] auto drop_item(inst_id made, const source& src) -> result<void>;
    // Warns of a `defer std.drop(move x)` in the scope of `x`, which drops it anyway
    auto check_deferred(inst_id call) -> void;
    // The call outside every generic that led to this body's instance, none for a plain function
    [[nodiscard]] auto first_use() const -> stdx::option<const instance_use&>;
    // Reports that `type`, which must be released by hand, is let go of
    auto report_unreleased(const types::type& type, const let_go& how) -> void;
    // What `node` leaves of a `type` it matches that must be released by hand, if anything
    [[nodiscard]] auto left_by(const pattern::node& node, gsl::span<const usize> covered)
        -> result<stdx::option<const types::type&>>;
    // What must be released in a `type` taken `apart` by `taken`, or in one that didn't match it
    [[nodiscard]] auto left_apart(const types::type&               type,
                                  std::vector<analyzer::part_path> taken,
                                  bool apart) const -> stdx::option<const types::type&>;
    // The compile-time memory `named` is in
    [[nodiscard]] auto known_place(ref named) const -> stdx::option<comptime_place>;
    // Remembers what the call at `inst` released of compile-time memory
    auto note_released(inst_id inst) -> void;
    // Remembers that the compile-time value at `at` was released
    auto settle_known(const comptime_place& at) -> void;
    // What the call at `inst` releases, of what it is called on and what it is given
    [[nodiscard]] auto released_by(inst_id inst) -> std::vector<ref>;
    // Whether `local` is the `self` of a type's own method, which is where that type is released
    [[nodiscard]] auto releases_itself(inst_id local) const -> bool;
    // The value in `type` that must be released by hand, `type` itself first
    [[nodiscard]] auto unreleased_part(const types::type& type) const
        -> stdx::option<const types::type&>;
    // Reports a call of `iface`'s `name` when that is a `drop`, which only the compiler calls
    [[nodiscard]] auto check_direct_call(const types::type& iface,
                                         std::string_view   name,
                                         const source&      src) -> result<void>;
    // What a field or an element is read out of, and its name there
    struct part_step {
        ref              object;
        std::string_view name;
    };
    [[nodiscard]] auto step_into(inst_id part) const -> stdx::option<part_step>;
    // The local a chain of field reads such as `p.a.b` starts from
    [[nodiscard]] auto root_of(ref part) const -> stdx::option<inst_id>;
    // Whether a local of `type` is dropped by its scope
    [[nodiscard]] auto needed(types::type& type) -> result<bool>;
    // Whether something bound by the end of `inst` has something to drop
    [[nodiscard]] auto may_drop(inst_id inst) -> result<bool>;
    // The local that `named` is or is a part of, and the path to it there
    [[nodiscard]] auto part_of(ref named) const
        -> std::pair<stdx::option<inst_id>, analyzer::part_path>;
    // The values of `pack`, which whoever takes them drops
    [[nodiscard]] auto take_pack(pack_ref pack) -> result<std::vector<operand>>;
    // Refuses to bind a closure that owns something to a `dyn Fn`, which only points at it
    [[nodiscard]] auto check_lent_closure(ref value, const types::type& to, const source& src)
        -> result<void>;
    // Drops what a `with` replaces, at run time and at compile time
    [[nodiscard]] auto let_go_of(const place& replaced, const source& src) -> result<void>;
    [[nodiscard]] auto let_go_of(ip::index replaced, types::type& type, const source& src)
        -> result<void>;
    // Refuses a store of `undefined` over something its owner would go on to drop
    [[nodiscard]] auto check_emptied(inst_id store, const operand& value) -> result<void>;
    // Notes where the instructions of `inst` end, for a flag that changes there
    auto note_emitted(inst_id inst) -> void;

  private:
    [[nodiscard]] auto drop_each(gsl::span<const inst_id> made, inst_id by, const source& src)
        -> result<void>;
    using drop_site = analyzer::drop_site;

  private:
    // Drops `local` at `inst`, part by part when something moves a part of it out
    [[nodiscard]] auto drop_local(inst_id inst, ref local) -> result<void>;
    [[nodiscard]] auto drop_part(const place& slot, drop_site site, const source& src)
        -> result<void>;
    [[nodiscard]] auto drop_known_parts(const comptime_place&            at,
                                        std::vector<analyzer::part_path> taken,
                                        const source&                    src,
                                        stdx::option<inst_id>            local) -> result<void>;
    // Reads what an exit takes with it out of the locals about to be dropped
    auto settle_carried(gsl::span<const ref> carried) -> result<void>;
    // Drops what `taken` leaves of the value at `slot`, whose variant decides what that is
    [[nodiscard]] auto drop_rest(const place&                     slot,
                                 std::vector<analyzer::part_path> taken,
                                 const source&                    src) -> result<void>;
    // Emits a drop of `slot` behind a branch for the move check to settle
    [[nodiscard]] auto emit_guarded(const place& slot, drop_site site, const source& src)
        -> result<void>;
    // Opens a branch for the move check to settle, giving the segment that goes on after it
    [[nodiscard]] auto open_guard(drop_site site) -> gir::segment_id;
    auto               close_guard(gir::segment_id after) -> void;
    // Whether the part of a `type` at `path` has something to drop
    [[nodiscard]] auto part_drops(const types::type& type, const analyzer::part_path& path) const
        -> bool;
    // Whether the scope that made it still has to drop what `body[at]` made
    [[nodiscard]] auto outlives_use(gsl::span<const inst_id> body, usize at) const -> bool;
    // Whether `lhs` is reached through a raw pointer, which may point at nothing yet
    [[nodiscard]] auto through_raw(ref lhs) const -> bool;
    // Whether `type` drops its field `name` on its own, so another part may be moved out
    [[nodiscard]] auto drops_field(const types::type& type, std::string_view name) const -> bool;
    // A method that releases what it is called on
    struct release_method {
        std::string_view name;
        bool             is_simple; // whether it is called with nothing and gives nothing back
    };
    [[nodiscard]] auto release_methods(const types::type& type) const
        -> std::vector<release_method>;
    // How a value of `type` is released, as a clause of an error
    [[nodiscard]] auto ways_to_release(const types::type&              type,
                                       gsl::span<const release_method> methods,
                                       const source&                   src) -> std::string;
    // A `defer` after the local's declaration that releases it
    [[nodiscard]] auto release_fixes(const let_go&                   how,
                                     gsl::span<const release_method> methods) const
        -> std::vector<diagnostic_fix>;
    // The end of what is emitted so far
    [[nodiscard]] auto emission_point() -> analyzer::emission;
    // The parts something in the body moves out of each local
    [[nodiscard]] auto taken_parts() -> const analyzer::taken_parts_t&;
    // The storage `local` keeps its value in, none when it has none to drop
    [[nodiscard]] auto storage_of(inst_id local) -> stdx::option<place>;

  private:
    analyzer& a_;
};

namespace comp {

class drops {
  public:
    explicit drops(compilation& c) noexcept : c_{c} {}

    // Whether a value of `type` has something to drop, itself or in what it holds
    [[nodiscard]] auto needed(types::type& type) -> result<bool>;
    // Whether a value of `type` must be released by hand, itself or in what it holds
    [[nodiscard]] auto must_release(types::type& type, bool frames = true) -> result<bool>;
    // Marks `n` when its attribute says so, once its fields are known
    auto mark_released(nominal& n) -> void;
    // Whether `n` is `@[must_release]` with no condition
    [[nodiscard]] static auto always_released(const nominal& n) -> bool;
    [[nodiscard]] auto        is_drop(const types::type& iface) -> bool;
    // Remembers that `n` implements `Drop`, once its fields are known
    [[nodiscard]] auto mark(nominal& n) -> result<void>;
    // Reports an instance its type's impl of `Drop` leaves out by a `where` clause
    [[nodiscard]] auto check_covered(types::type& type) -> result<void>;
    // Reports an impl of `Drop` for something that can't have one
    auto check_impl(const impl_entry& entry, const types::type& target) -> void;

  private:
    // Whether an impl names `builtin.Drop`, read from its source since nothing is resolved yet
    [[nodiscard]] static auto names_drop(const impl_entry& entry) -> bool;
    // Evaluates what the resolved `type` and what it holds left for later
    [[nodiscard]] auto        settle_held(types::type& type) -> result<void>;
    [[nodiscard]] auto        settle_release(nominal& n) -> result<void>;
    [[nodiscard]] static auto release_condition(const nominal& n) -> gsl::span<const inst_id>;
    auto                      add_released(const nominal& n) -> void;
    // Refuses a droppable field where nothing could tell when to drop it
    [[nodiscard]] auto check_fields(const nominal& n) -> result<void>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
