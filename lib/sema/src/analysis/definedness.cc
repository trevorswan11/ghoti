#include <algorithm>
#include <iterator>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "bounded_bodies.hh"
#include "drops.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/segment.hh"
#include "init.hh"
#include "iteration.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

enum class status : u8 {
    DEFINED,
    UNDEFINED,
    MAYBE, // undefined on some paths here and defined on others
};

// A set of a binding's leaves, as sorted ranges of leaf numbers that neither overlap nor touch
class field_set {
  public:
    // The leaves from `lo` up to but not including `hi`
    struct range {
        usize lo;
        usize hi;

        [[nodiscard]] auto operator==(const range&) const noexcept -> bool = default;
    };

  public:
    [[nodiscard]] static auto of(range leaves) -> field_set {
        field_set out;
        if (leaves.lo < leaves.hi) { out.ranges_.emplace_back(leaves); }
        return out;
    }

    auto merge(const field_set& other) -> void {
        std::vector<range> all;
        all.reserve(ranges_.size() + other.ranges_.size());
        std::ranges::merge(
            ranges_, other.ranges_, std::back_inserter(all), {}, &range::lo, &range::lo);
        ranges_.clear();
        for (const auto& next : all) {
            if (!ranges_.empty() && next.lo <= ranges_.back().hi) {
                ranges_.back().hi = std::max(ranges_.back().hi, next.hi);
            } else {
                ranges_.emplace_back(next);
            }
        }
    }

    // The leaves in both
    [[nodiscard]] static auto both(const field_set& a, const field_set& b) -> field_set {
        field_set out;
        for (usize i{0}, j{0}; i < a.ranges_.size() && j < b.ranges_.size();) {
            const auto lo{std::max(a.ranges_[i].lo, b.ranges_[j].lo)};
            const auto hi{std::min(a.ranges_[i].hi, b.ranges_[j].hi)};
            if (lo < hi) { out.ranges_.emplace_back<range>({lo, hi}); }
            a.ranges_[i].hi < b.ranges_[j].hi ? ++i : ++j;
        }
        return out;
    }

    // The leaves in `a` that aren't in `b`
    [[nodiscard]] static auto without(const field_set& a, const field_set& b) -> field_set {
        field_set out;
        usize     j{0};
        for (auto rest : a.ranges_) {
            while (j < b.ranges_.size() && b.ranges_[j].hi <= rest.lo) { ++j; }
            for (usize k{j}; k < b.ranges_.size() && b.ranges_[k].lo < rest.hi; ++k) {
                if (rest.lo < b.ranges_[k].lo) {
                    out.ranges_.emplace_back<range>({rest.lo, b.ranges_[k].lo});
                }
                rest.lo = std::max(rest.lo, b.ranges_[k].hi);
            }
            if (rest.lo < rest.hi) { out.ranges_.emplace_back(rest); }
        }
        return out;
    }

    [[nodiscard]] auto contains(const field_set& other) const -> bool {
        return without(other, *this).empty();
    }

    // Every leaf there could be, however many a binding has
    [[nodiscard]] static auto all() -> field_set {
        return of({0, std::numeric_limits<usize>::max()});
    }

    [[nodiscard]] auto ranges() const noexcept -> gsl::span<const range> { return ranges_; }

    [[nodiscard]] auto size() const noexcept -> usize {
        usize total{0};
        for (const auto& r : ranges_) { total += r.hi - r.lo; }
        return total;
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return ranges_.empty(); }

    [[nodiscard]] auto operator==(const field_set&) const noexcept -> bool = default;

  private:
    std::vector<range> ranges_;
};

struct binding_state {
    status is{status::DEFINED};
    // The store or move that last left the binding undefined
    stdx::option<inst_id> cause{};
    // Whether its value was handed on, so even a borrow of it is a use of nothing
    bool moved{false};
    // Whether a field was moved out, so a use of the whole or of that field is an error
    bool holed{false};
    // The fields every path here has written, by leaf, while it is not yet defined
    field_set written{};
    // The fields that nothing has to release here, which were released or hold nothing to
    field_set settled{};
    // The last store of an item to drop in an array that doesn't hold them all yet
    stdx::option<inst_id> partly{};

    [[nodiscard]] auto operator==(const binding_state&) const noexcept -> bool = default;
};

// What a load of a whole local is for
enum class load_use : u8 {
    READ,
    NONE,  // `_ = x`, or a `for` that borrows its elements
    LEAVE, // `return x` or `break :label x`, after which the binding is out of reach
    WRITE, // a `for` that captures its elements by `&mut`, or a memory builtin's destination
};

// One step into a value: a field, an element at a known index, or one at a runtime index
struct path_step {
    std::string_view    field{};
    stdx::option<usize> index{};

    [[nodiscard]] auto runtime_index() const noexcept -> bool { return field.empty() && !index; }

    [[nodiscard]] auto operator==(const path_step&) const noexcept -> bool = default;
};

// The steps through which a leaf of a value is reached, outermost first
using field_path = std::vector<path_step>;

// How a binding's leaves are numbered: each part holds `size` leaves from its own first one
struct part_layout {
    // A field of a struct part, and where its leaves start within the part's
    struct field_entry {
        std::string_view name;
        usize            part;
        usize            offset;
    };

    usize size{1};
    // An array tracked whole, whose static `len` and `ptr` are read without its value
    bool                     whole_array{false};
    std::vector<field_entry> fields{};
    // The part each element of an array tracked by its elements is laid out as
    stdx::option<usize> element{};
    usize               len{0};
};

// A binding's parts, its own first, none for a binding tracked whole
using layout = std::vector<part_layout>;

using bindings = std::vector<binding_state>;
// None where no path arrives, as after a `return`
using flow_state = stdx::option<bindings>;
using pending    = ankerl::unordered_dense::map<inst_id, flow_state>;

[[nodiscard]] auto same(const flow_state& a, const flow_state& b) -> bool {
    if (!a || !b) { return !a && !b; }
    return *a == *b;
}

// What of a binding on one path nothing has to release, where it may hold no value at all
[[nodiscard]] auto settled_on(const binding_state& held) -> field_set {
    if (held.is != status::UNDEFINED) { return held.settled; }
    auto none{field_set::without(field_set::all(), held.written)};
    none.merge(held.settled);
    return none;
}

[[nodiscard]] auto join(flow_state a, const flow_state& b) -> flow_state {
    if (!a) { return b; }
    if (!b) { return a; }
    for (usize i{0}; i < a->size(); ++i) {
        auto&       mine{(*a)[i]};
        const auto& theirs{(*b)[i]};
        if (mine == theirs) { continue; }
        const auto& why{mine.is == status::DEFINED ? theirs : mine};
        const bool  undefined{mine.is == status::UNDEFINED && theirs.is == status::UNDEFINED};
        // A defined side has written every field, so the other side's fields are what both did
        auto written{mine.is == status::DEFINED ? theirs.written
                     : theirs.is == status::DEFINED
                         ? mine.written
                         : field_set::both(mine.written, theirs.written)};
        // One both paths define owes what either does
        const bool defined{mine.is == status::DEFINED && theirs.is == status::DEFINED};
        auto       settled{field_set::both(settled_on(mine), settled_on(theirs))};
        mine = {.is      = undefined ? status::UNDEFINED
                           : defined ? status::DEFINED
                                     : status::MAYBE,
                .cause   = why.cause,
                .moved   = why.moved,
                .holed   = mine.holed || theirs.holed,
                .written = std::move(written),
                .settled = std::move(settled),
                .partly  = mine.partly ? mine.partly : theirs.partly};
    }
    return a;
}

// A use of a tracked binding that reads none of its value
[[nodiscard]] constexpr auto uses_place_only(tag t) noexcept -> bool {
    switch (t) {
    case tag::field_val:
    case tag::field_ptr:
    case tag::elem_val:
    case tag::elem_ptr:
    case tag::slice:
    case tag::ref_of:
    case tag::address_of:
    case tag::discard:
    case tag::for_iter:   return true;
    default:              return false;
    }
}

// Whether `t` borrows or hands on all of a binding it names, not just a field
[[nodiscard]] constexpr auto reaches_whole(tag t) noexcept -> bool {
    return t == tag::ref_of || t == tag::address_of || t == tag::slice || t == tag::closure ||
           t == tag::field_call || t == tag::await_future || t == tag::for_iter;
}

// Whether a value is built from its operands, as a call's is and what a `match` tests isn't
[[nodiscard]] constexpr auto builds_value(tag t) noexcept -> bool {
    switch (t) {
    case tag::match:
    case tag::block:
    case tag::block_comptime:
    case tag::condbr:
    case tag::condbr_comptime:
    case tag::unwrap_branch:
    case tag::eval_branch:
    case tag::loop:
    case tag::for_iter:
    case tag::bool_and:
    case tag::bool_or:
    case tag::closure:
    case tag::deferred:        return false;
    default:                   return true;
    }
}

// Declarations nested in a body, which run as bodies of their own or not at all
[[nodiscard]] constexpr auto is_nested_declaration(tag t) noexcept -> bool {
    switch (t) {
    case tag::func:
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl:
    case tag::impl_decl:
    case tag::type_of:
    case tag::probe:          return true;
    default:                  return false;
    }
}

} // namespace

// The note on a copy reported at the call that led to it
constexpr std::string_view COPY_MADE_HERE{"the copy is made here"};

// Walks a function's analyzed body in order, tracking which locals hold a value
class definedness {
  public:
    // `evaluated` says the body ran at compile time, where Sema followed one path of it
    definedness(analyzer& a, bool evaluated) noexcept
        : a_{a}, mod_{a.mod()}, marked_{a.comp_.ctx().move_only_types}, evaluated_{evaluated},
          comptime_depth_{evaluated ? 1U : 0U} {}

    auto run(gsl::span<const inst_id> body) -> void {
        collect(body);
        for (const auto temp : a_.temps_) { track(temp); }
        for (const auto& site : a_.drop_sites_) {
            const bool local{names_value(inst_ref(site.local)) ||
                             tracks_alloc(inst_ref(site.local))};
            if (local && (must_release(*site.type) || is_pack(inst_ref(site.local)))) {
                track(site.local);
            }
        }
        if (!evaluated_ && !a_.comp_.ctx().must_release_types.empty()) {
            note_released_items(body);
        }
        note_deferred_waits(body);
        check_implicit_reads();
        if (tracked_.empty() && !copies_matter_ && a_.drop_sites_.empty()) { return; }
        const auto reported{a_.comp_.report_count()};
        DISCARD(walk(body, at_entry()));
        for (const auto inst : skipped_) { a_.skip_release(inst); }
        if (!evaluated_ && a_.comp_.report_count() == reported) { settle_drops(body); }
    }

    // Whether each of `params` still holds its value once `defaults` ran one after another
    [[nodiscard]] auto run_defaults(gsl::span<const gsl::span<const inst_id>> defaults,
                                    gsl::span<const inst_id>                  params) -> bool {
        const auto reported{a_.comp_.report_count()};
        for (const auto body : defaults) { collect(body); }
        for (const auto temp : a_.temps_) { track(temp); }
        for (const auto body : defaults) {
            const bool releases{!evaluated_ && !a_.comp_.ctx().must_release_types.empty()};
            if (releases) { note_released_items(body); }
        }
        check_implicit_reads();
        if (tracked_.empty() && !copies_matter_) { return a_.comp_.report_count() == reported; }

        flow_state state{at_entry()};
        for (const auto body : defaults) {
            if (!state) { return true; }
            state = walk(body, std::move(*state));
        }
        for (usize i{0}; i < params.size() && state; ++i) {
            const auto binding{tracked(inst_ref(params[i]))};
            if (!binding) { continue; }
            const auto& held{(*state)[*binding]};
            if ((!held.moved && !held.holed) || !held.cause) { continue; }
            DISCARD(a_.comp_.report(
                a_.u_,
                mod_.src_of(*held.cause),
                sema::error::READ_OF_UNDEFINED,
                fmt::format("This default moves '{}', which the function is given as well; borrow "
                            "it, or clone it",
                            name_of(*binding))));
        }
        return a_.comp_.report_count() == reported;
    }

  private:
    // A field of a tracked binding, reached through a chain of field places
    struct field_place {
        usize      binding;
        field_path path;
    };

    // What an exit finds where it may drop a value
    enum class verdict : u8 {
        ALWAYS,
        NEVER,
        FLAG, // some paths here moved it and others didn't
    };

    // A value whose drop asks a flag, and the slot the flag is in
    struct flagged {
        usize      binding;
        field_path path;
        gir::value slot;
        // Each instruction that changes whether it holds a value, and to what
        ankerl::unordered_dense::map<inst_id, bool> changes{};
    };

  private:
    template <typename OnRef, typename OnBody>
    auto each_operand(inst_id inst, const OnRef& on_ref, const OnBody& on_body) const -> void {
        uir::each_operand(mod_, inst, on_ref, on_body);
    }

    [[nodiscard]] auto is_undefined(ref value) const -> bool {
        if (value == to_ref(well_known::undefined)) { return true; }
        const auto inst{as_inst(value)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end()) { return false; }
        // What was read out of memory held a value then, though a move may have emptied it since
        const auto t{mod_.tag_of(*inst)};
        const bool made{t == tag::call || t == tag::field_call || t == tag::builtin ||
                        t == tag::decl_val};
        if (evaluated_ && !made) { return false; }
        const auto known{a_.comptime_value(held->second)};
        return known && known_is<ip::undefined_value>(a_.comp_.constants(), *known);
    }

    // A value an evaluated body computed holds for the path it took, unless `forced` to be known
    [[nodiscard]] auto known_condition(ref cond, bool forced = false) const -> stdx::option<bool> {
        if (cond == to_ref(well_known::bool_true)) { return true; }
        if (cond == to_ref(well_known::bool_false)) { return false; }
        const auto inst{as_inst(cond)};
        if (evaluated_ && inst && mod_.tag_of(*inst) == tag::failure_is_set) {
            return unwrap{a_}.known_failure(*as_inst(mod_.data_of(*inst).un.operand));
        }
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end() || (evaluated_ && !forced)) { return stdx::none; }
        const auto known{a_.comptime_value(held->second)};
        if (!known) { return stdx::none; }
        if (const auto value{known_as<bool>(a_.comp_.constants(), *known)}) { return *value; }
        return stdx::none;
    }

    [[nodiscard]] auto tracked(ref r) const -> stdx::option<usize> {
        const auto inst{as_inst(r)};
        if (!inst) { return stdx::none; }
        if (const auto it{tracked_.find(*inst)}; it != tracked_.end()) { return it->second; }
        return stdx::none;
    }

    [[nodiscard]] auto move_only(ref r) -> bool {
        const auto type{a_.type_owned(r)};
        return type && move_only_type(*type);
    }

    [[nodiscard]] auto move_only_type(const types::type& type) -> bool {
        const auto [known, fresh]{copyable_.try_emplace(&type, false)};
        if (fresh) { known->second = !types::is_move_only(marked_, type); }
        copies_matter_ = copies_matter_ || !known->second;
        return !known->second;
    }

    [[nodiscard]] auto must_release(const types::type& type) const -> bool {
        // What a body that ran at compile time let go of was reported as it did
        return !evaluated_ && types::must_release(a_.comp_.ctx().must_release_types, type);
    }

    // Whether `r` is a pack of values, some of which the function drops
    [[nodiscard]] auto is_pack(ref r) const -> bool {
        const auto inst{as_inst(r)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        return held != a_.values_.end() && held->second.is<pack_ref>();
    }

    // Whether `t` takes the values of a pack, rather than looking at one or counting them
    [[nodiscard]] auto takes_pack(inst_id inst, ref pack) const -> bool {
        switch (mod_.tag_of(inst)) {
        case tag::for_iter: {
            using enum ast::type_modifier::modifier;
            auto rec{a_.record(inst)};
            rec.skip_str().skip_u32();
            const auto iterables{rec.refs_field()};
            return std::ranges::any_of(rec.body_field(), [&](inst_id bound) {
                if (mod_.tag_of(bound) != tag::bind) { return false; }
                auto       how{a_.record(bound)};
                const auto slot{how.skip_str().u32_field()};
                const auto by{static_cast<ast::type_modifier::modifier>(how.u32_field())};
                return by == VALUE && slot < iterables.size() && iterables[slot] == pack;
            });
        }
        case tag::call:
        case tag::field_call:
        case tag::init_struct:
        case tag::init_array:
        case tag::let_value:
        case tag::store:
        case tag::ret:
        case tag::ret_value:
        case tag::break_to:
        case tag::yield:       return true;
        default:               return false;
        }
    }

    // An immutable binding, which every use names directly
    [[nodiscard]] auto names_value(ref r) const -> bool {
        const auto inst{as_inst(r)};
        if (!inst) { return false; }
        const auto t{mod_.tag_of(*inst)};
        return t == tag::let_value || t == tag::param || t == tag::bind;
    }

    // A value the closure being walked captured, which stays in it for the next call
    [[nodiscard]] auto names_capture(ref r) const -> bool {
        const auto inst{as_inst(r)};
        return inst && mod_.tag_of(*inst) == tag::capture;
    }

    [[nodiscard]] auto declared_undefined(inst_id let) const -> bool {
        auto rec{a_.record(let)};
        rec.skip_str().skip_ref();
        const auto init{rec.ref_field()};
        return init && is_undefined(*init);
    }

    // Finds the locals a store or a move leaves undefined, which are the only ones worth tracking
    auto collect(gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            const auto t{mod_.tag_of(inst)};
            if (is_nested_declaration(t)) { continue; }
            if (t == tag::store) {
                const auto& d{mod_.data_of(inst)};
                const auto  target{as_inst(d.bin.lhs)};
                if (target && mod_.tag_of(*target) == tag::alloc_mut && is_undefined(d.bin.rhs)) {
                    track(*target);
                }
                note_indexed_write(d.bin.lhs);
            }
            if (t == tag::ref_of || t == tag::address_of || t == tag::slice) {
                note_indexed_write(*a_.record(inst).ref_field());
            }

            if (t == tag::move) { track_root(mod_.data_of(inst).un.operand); }
            if (t == tag::await_future || (t == tag::field_call && takes_by_value(inst))) {
                const auto taken{*a_.record(inst).ref_field()};
                if (lends_move_only(taken)) { track_root(taken); }
            }
            if (t == tag::ret_value || t == tag::ret) {
                note_returned(mod_.data_of(inst).un.operand);
            }

            if (t == tag::let_value && declared_undefined(inst)) { track(inst); }
            if (drops{a_}.is_taken_apart(inst)) { track(inst); }
            // What an exit drops is named without being used
            if (t == tag::drops || t == tag::drop_temps || t == tag::drop_subject) { continue; }
            if (t == tag::discard && holds_drop(mod_.data_of(inst).un.operand)) {
                const auto named{mod_.data_of(inst).un.operand};
                const auto read{as_inst(named)};
                const bool loads{read && mod_.tag_of(*read) == tag::load};
                const auto local{loads ? mod_.data_of(*read).un.operand : named};
                if (names_value(local) || tracks_alloc(local)) { track(*as_inst(local)); }
            }

            // A move-only binding may be handed on by a `return` or a `break`, which moves it
            const auto operand{t == tag::load ? mod_.data_of(inst).un.operand : ref{}};
            const bool reads_part{t == tag::load || t == tag::field_val || t == tag::elem_val ||
                                  t == tag::deref};
            if (reads_part && move_only(inst_ref(inst))) {
                if (tracks_alloc(operand)) { track(*as_inst(operand)); }
                if (t == tag::load && holds_drop(inst_ref(inst))) { track_root(operand); }
            }
            // A field set to `undefined` is dropped there, and has nothing to drop after it
            if (t == tag::store && is_undefined(mod_.data_of(inst).bin.rhs) &&
                holds_drop(mod_.data_of(inst).bin.lhs)) {
                track_root(mod_.data_of(inst).bin.lhs);
            }
            each_operand(
                inst,
                [&](ref r) {
                    if (names_value(r) && move_only(r)) { track(*as_inst(r)); }
                    if (names_capture(r)) { DISCARD(move_only(r)); }
                },
                [&](gsl::span<const inst_id> nested) { collect(nested); });
        }
    }

    // What a `return` hands on: its value, and each value that one is built from
    auto note_returned(ref value) -> void {
        const auto inst{as_inst(value)};
        if (!inst || names_value(value) || !returned_.insert(*inst).second) { return; }
        // What a `match` or an `if` tests isn't part of what its arms yield
        if (!builds_value(mod_.tag_of(*inst))) { return; }
        each_operand(*inst, [&](ref part) { note_returned(part); }, [](auto) {});
    }

    [[nodiscard]] auto tracks_alloc(ref r) const -> bool {
        const auto inst{as_inst(r)};
        return inst && mod_.tag_of(*inst) == tag::alloc_mut;
    }

    // Tracks the local that `part` is, or is a field of
    auto track_root(ref part) -> void {
        const auto root{root_of(part)};
        if (root && (names_value(inst_ref(*root)) || tracks_alloc(inst_ref(*root)))) {
            track(*root);
        }
    }

    // What a chain of fields starts from
    [[nodiscard]] auto root_of(ref part) const -> stdx::option<inst_id> {
        auto at{as_inst(part)};
        while (at && (mod_.tag_of(*at) == tag::field_ptr || mod_.tag_of(*at) == tag::field_val)) {
            at = as_inst(*a_.record(*at).ref_field());
        }
        return at;
    }

    auto track(inst_id binding) -> void {
        if (tracked_.try_emplace(binding, tracked_.size()).second) { order_.emplace_back(binding); }
    }

    [[nodiscard]] auto walk(gsl::span<const inst_id> body, flow_state state) -> flow_state {
        const auto outer{std::exchange(exit_, exit_of(body))};
        const auto restore{gsl::finally([&] { exit_ = outer; })};
        for (usize i{0}; i < body.size() && state; ++i) {
            const auto inst{body[i]};
            const auto t{mod_.tag_of(inst)};
            rest_ = body.subspan(i + 1);
            if (t == tag::str) { continue; }
            if (t == tag::yield) {
                const auto before{flags_.empty() ? flow_state{} : state};
                check_uses(inst, *state);
                take_temps(inst, *state);
                note_handed(inst);
                if (before) { note_changes(inst, *before, *state); }
                return state;
            }

            // Sema stops at what nothing reaches, such as code after a call that never returns
            if (!evaluated_ && !a_.values_.contains(inst)) { return stdx::none; }
            const auto before{flags_.empty() ? flow_state{} : state};
            // A receiver that is copied first is read before the arguments give it a value
            if (const auto calls{a_.receiver_reads_.find(inst)};
                calls != a_.receiver_reads_.end()) {
                for (const auto call : calls->second) {
                    if (!state || !reads_first(call)) { continue; }
                    state = call_method(call, std::move(*state));
                }
                if (!state) { return state; }
            }
            state =
                step(inst, std::move(*state), t == tag::load ? use_of(body, i) : load_use::READ);
            note_handed(inst);
            if (before && state) { note_changes(inst, *before, *state); }
            // The turn that left doesn't end the others
            const bool one_turn{every_turn_ && unrolling_ > 0};
            if (!one_turn && (a_.path_ends_.contains(inst) || never_returns(inst))) {
                return stdx::none;
            }
        }
        if (state) { settle_part(stdx::none, *state); }
        pending_part_.reset();
        return state;
    }

    // An exit hands a value on once, and what names it after that is another path
    auto note_handed(inst_id exit) -> void {
        const auto t{mod_.tag_of(exit)};
        if (t == tag::drops) { return; }
        if (!exiting_.empty() && (t == tag::ret || t == tag::ret_value || t == tag::break_to ||
                                  t == tag::yield || t == tag::unwrap)) {
            std::vector<ref> gone;
            each_operand(exit, [&](ref r) { gone.emplace_back(r); }, [](auto) {});
            for (const auto part : drops{a_}.parts_of(gone)) { exiting_.erase(part); }
        }
        bool took{false};
        each_operand(exit, [&](ref r) { took = took || r == handed_on_; }, [](auto) {});
        if (took) { handed_on_ = to_ref(well_known::none); }
    }

    // What becomes of the value `body[at]` loads, which decides whether the load reads it at all
    [[nodiscard]] auto use_of(gsl::span<const inst_id> body, usize at) const -> load_use {
        const auto loaded{inst_ref(body[at])};
        const auto rest{body.subspan(at + 1)};
        if (!rest.empty() && mod_.tag_of(rest.front()) == tag::discard &&
            mod_.data_of(rest.front()).un.operand == loaded) {
            return load_use::NONE;
        }
        // The value an exit takes with it is read before the locals it leaves are dropped
        for (const auto next : rest) {
            if (leaves_with(next, loaded)) { return load_use::LEAVE; }
            if (mod_.tag_of(next) != tag::drops) { break; }
        }

        // A memory builtin such as `@memset` fills the buffer it is given first
        if (!rest.empty() && mod_.tag_of(rest.front()) == tag::mem_view &&
            mod_.data_of(rest.front()).un.operand == loaded) {
            const bool destination{mod_.data_of(rest.front()).un.aux >= MEM_VIEW_BUILTIN};
            return destination ? load_use::WRITE : load_use::READ;
        }

        if (const auto by_name{field_use(loaded, rest)}) { return *by_name; }
        return loop_use(loaded, rest).value_or(load_use::READ);
    }

    // How `@field(loaded, name)` among `rest` is used, none when it is read or isn't there
    [[nodiscard]] auto field_use(ref loaded, gsl::span<const inst_id> rest) const
        -> stdx::option<load_use> {
        const auto call{std::ranges::find_if(rest, [&](inst_id i) {
            if (!reads_field_by_name(i)) { return false; }
            auto rec{a_.record(i)};
            rec.skip_u32();
            const auto args{rec.refs_field()};
            return !args.empty() && args.front() == loaded;
        })};
        if (call == rest.end()) { return stdx::none; }

        // A name known only as the program is analyzed fills the whole, as a `&mut` to it does
        const auto field{inst_ref(*call)};
        for (const auto next : rest.subspan(static_cast<usize>(call - rest.begin()) + 1)) {
            const auto t{mod_.tag_of(next)};
            if (t == tag::store && mod_.data_of(next).bin.lhs == field) { return load_use::WRITE; }
            if (t != tag::ref_of && t != tag::address_of) { continue; }
            auto rec{a_.record(next)};
            if (*rec.ref_field() != field) { continue; }
            const bool writable{(rec.u32_field() & (flags::MUT | flags::LENIENT)) != 0};
            return writable ? load_use::WRITE : load_use::NONE;
        }
        return stdx::none;
    }

    // How a `for` among `rest` takes `iterated`, as its captures say, none when none walks it
    [[nodiscard]] auto loop_use(ref iterated, gsl::span<const inst_id> rest) const
        -> stdx::option<load_use> {
        const auto loop{
            std::ranges::find(rest, tag::for_iter, [&](inst_id i) { return mod_.tag_of(i); })};
        if (loop == rest.end()) { return stdx::none; }
        auto rec{a_.record(*loop)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        const auto slot{std::ranges::find(iterables, iterated)};
        if (slot == iterables.end()) { return stdx::none; }
        // Its `view` reads the whole of it, however the items are taken
        if (views(*loop, iterated)) { return load_use::READ; }

        using enum ast::type_modifier::modifier;
        for (const auto inst : rec.body_field()) {
            if (mod_.tag_of(inst) != tag::bind) { break; }
            auto bound{a_.record(inst)};
            bound.skip_str();
            if (bound.u32_field() != static_cast<u32>(slot - iterables.begin())) { continue; }
            switch (static_cast<ast::type_modifier::modifier>(bound.u32_field())) {
            case MUT_REF:
            case MUT_PTR: return load_use::WRITE;
            case REF:
            case PTR:     return load_use::NONE;
            default:      return load_use::READ;
            }
        }
        return load_use::READ;
    }

    // Whether `loop` walks `iterated` through a `view`, which only borrows it
    [[nodiscard]] auto views(inst_id loop, ref iterated) const -> bool {
        auto rec{a_.record(loop)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        const auto over{as_inst(iterated)};
        if (!over || mod_.tag_of(*over) == tag::range) { return false; }
        for (usize i{0}; i < iterables.size(); ++i) {
            if (iterables[i] == iterated && a_.viewed_.contains(iteration{a_}.item_at(loop, i))) {
                return true;
            }
        }
        return false;
    }

    // A builtin that ends the path it is on, which an evaluated body leaves no other trace of
    [[nodiscard]] auto never_returns(inst_id inst) const -> bool {
        if (!evaluated_ || mod_.tag_of(inst) != tag::builtin) { return false; }
        const auto which{static_cast<syntax::builtin_t>(a_.record(inst).u32_field())};
        return which == syntax::builtin_t::PANIC || which == syntax::builtin_t::TRAP ||
               which == syntax::builtin_t::COMPILE_ERROR || which == syntax::builtin_t::FAIL;
    }

    // Whether what uses the value `made` only borrows it, however much is evaluated in between
    [[nodiscard]] auto only_lent(ref made) const -> bool {
        return std::ranges::any_of(rest_, [&](const auto next) {
            const auto  t{mod_.tag_of(next)};
            const auto& d{mod_.data_of(next)};
            const bool  compares{t >= tag::cmp_eq && t <= tag::cmp_ge};
            if (compares && (d.bin.lhs == made || d.bin.rhs == made)) { return true; }
            // A call runs the closure it calls where it is
            if (t == tag::call && *a_.record(next).ref_field() == made) { return true; }
            if (t == tag::builtin && reads_tag_only(next, made)) { return true; }
            if (t == tag::for_iter && views(next, made)) { return true; }
            // A test takes only what its captures do, which is judged there
            if (t == tag::match && matches(next, made)) { return true; }
            if (t == tag::unwrap_branch && *a_.record(next).ref_field() == made) { return true; }
            return a_.borrowed_args_.contains(analyzer::borrowed_key(next, made));
        });
    }

    // Whether the `match` at `inst` tests `value`, alone or beside others
    [[nodiscard]] auto matches(inst_id inst, ref value) const -> bool {
        auto rec{a_.record(inst)};
        if (const auto only{rec.ref_field()}) { return *only == value; }
        rec.skip_u32();
        for (auto count{rec.count()}; count > 0; --count) {
            if (rec.ref_field() == value) { return true; }
            rec.skip_str();
        }
        return false;
    }

    // Whether the builtin `call` reads no more of `value` than which variant it is
    [[nodiscard]] auto reads_tag_only(inst_id call, ref value) const -> bool {
        auto       rec{a_.record(call)};
        const auto which{static_cast<syntax::builtin_t>(rec.u32_field())};
        return (which == syntax::builtin_t::TAG_NAME || which == syntax::builtin_t::BACKING_INT) &&
               std::ranges::contains(rec.refs_field(), value);
    }

    [[nodiscard]] auto reads_field_by_name(inst_id inst) const -> bool {
        if (mod_.tag_of(inst) != tag::builtin) { return false; }
        const auto which{static_cast<syntax::builtin_t>(a_.record(inst).u32_field())};
        return which == syntax::builtin_t::FIELD;
    }

    // Whether what follows borrows or assigns the place `inst` names, reading nothing out of it
    [[nodiscard]] auto used_as_place(inst_id inst) const -> bool {
        if (rest_.empty()) { return false; }
        const auto  next{rest_.front()};
        const auto  t{mod_.tag_of(next)};
        const auto& d{mod_.data_of(next)};
        if (t == tag::store) { return d.bin.lhs == inst_ref(inst); }
        const bool borrows{t == tag::ref_of || t == tag::address_of};
        return borrows && *a_.record(next).ref_field() == inst_ref(inst);
    }

    // Whether `inst` is the `return` or `break` that carries `value` out
    [[nodiscard]] auto leaves_with(inst_id inst, ref value) const -> bool {
        const auto  t{mod_.tag_of(inst)};
        const auto& d{mod_.data_of(inst)};
        if (t == tag::ret_value || t == tag::ret) { return d.un.operand == value; }
        if (t == tag::drops) { return carries_own(inst, value); }
        return t == tag::break_to && d.bin.rhs == value;
    }

    [[nodiscard]] auto step(inst_id inst, bindings state, load_use use) -> flow_state {
        const auto  t{mod_.tag_of(inst)};
        const auto& d{mod_.data_of(inst)};
        if (is_nested_declaration(t)) { return state; }
        if (t == tag::drops) {
            leave_drops(inst, state);
            return state;
        }
        if (t == tag::drop_temps) {
            settle_part(inst, state);
            // An exit takes what it carries before the rest is dropped
            auto rec{a_.record(inst)};
            rec.skip_ref();
            const auto carried{rec.refs_field()};
            if ((rec.u32_field() & flags::TEMPS_END) == 0) {
                take_parts(inst, carried, state);
                for (const auto part : drops{a_}.parts_of(carried)) { exiting_.insert(part); }
            }
            left_.insert_or_assign(inst, state);
            return state;
        }
        if (t == tag::temps || t == tag::drop_subject) { return state; }
        check_uses(inst, state);
        take_temps(inst, state);
        // A new one each time it is made
        if (const auto made{a_.temps_.contains(inst) ? tracked(inst_ref(inst)) : stdx::none}) {
            state[*made] = {};
        }
        if (t == tag::store || t == tag::discard) { left_.insert_or_assign(inst, state); }
        if (t == tag::discard) { drop_discarded(inst, state); }

        switch (t) {
        // A declaration a loop runs again makes a new binding, whatever became of the last one
        case tag::alloc_mut:
        case tag::bind:
            if (const auto binding{tracked(inst_ref(inst))}) { state[*binding] = {}; }
            return state;
        case tag::let_value:
            if (const auto binding{tracked(inst_ref(inst))}) {
                state[*binding] = declared_undefined(inst)
                                      ? binding_state{.is = status::UNDEFINED, .cause = inst}
                                      : binding_state{};
                auto       rec{a_.record(inst)};
                const auto init{rec.skip_str().skip_ref().ref_field()};
                if (init) { settle_stored(inst_ref(inst), *init, state); }
            }
            return state;
        case tag::move:
            if (const auto binding{tracked(d.un.operand)}) {
                settled_as_moved_.insert_or_assign(inst,
                                                   std::pair{*binding, state[*binding].settled});
            }
            take_out(inst, d.un.operand, state);
            return state;
        case tag::with_init:    check_replaced(inst); return state;
        // What a cancelled wait runs leaves the function, so it changes nothing after the wait
        case tag::await_future: {
            auto       rec{a_.record(inst)};
            const auto future{*rec.ref_field()};
            if (move_only(future)) { hand_on(inst, future, state); }
            rec.skip_u32();
            const auto cancel{rec.body_field()};
            note_late_stop(cancel);
            if (ran(cancel)) { DISCARD(walk(cancel, state)); }
            return state;
        }
        case tag::gen_yield: {
            auto rec{a_.record(inst)};
            rec.skip_ref();
            const auto cancel{rec.body_field()};
            note_late_stop(cancel);
            if (ran(cancel)) { DISCARD(walk(cancel, state)); }
            return state;
        }
        case tag::gen_start: {
            DISCARD(walk(a_.record(inst).body_field(), state));
            return state;
        }
        case tag::elem_val: {
            take_apart(inst, state);
            return state;
        }
        case tag::field_val: {
            // Only the end of a chain such as `p.a.b` is read
            const auto next{rest_.empty() ? stdx::none : stdx::option<inst_id>{rest_.front()}};
            const bool goes_on{next && mod_.tag_of(*next) == tag::field_val &&
                               *a_.record(*next).ref_field() == inst_ref(inst)};
            // Destructuring takes each part it names out of its hidden local
            if (!goes_on && take_apart(inst, state)) { return state; }
            const auto place{goes_on ? stdx::none : field_place_of(inst_ref(inst))};
            if (place && state[place->binding].holed) { read_field(*place, inst, state); }
            return state;
        }
        case tag::load: {
            if (take_apart(inst, state)) { return state; }
            const auto binding{tracked(d.un.operand)};
            const bool reads{use == load_use::READ || use == load_use::LEAVE};
            if (const auto place{binding ? stdx::none : field_place_of(d.un.operand)}) {
                if (reads) { read_field(*place, inst, state); }
                if (use == load_use::WRITE) { lend_field(*place, inst, true, state); }
            }
            if (binding && reads) { read(*binding, inst, state); }
            if (binding && use == load_use::WRITE) { fill(*binding, state); }
            if (!reads || !move_only(inst_ref(inst)) || only_lent(inst_ref(inst))) { return state; }

            // Leaving with a whole binding hands it on, and any other read would copy it
            if (binding && (use == load_use::LEAVE || returned_.contains(inst) ||
                            hands_on_unmarked(inst_ref(inst)))) {
                state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
            } else {
                copy(inst, d.un.operand, inst_ref(inst));
            }
            return state;
        }
        case tag::store:
            if (const auto binding{tracked(d.bin.lhs)}) {
                state[*binding] = is_undefined(d.bin.rhs)
                                      ? binding_state{.is = status::UNDEFINED, .cause = inst}
                                      : binding_state{};
                settle_stored(d.bin.lhs, d.bin.rhs, state);
            } else if (const auto place{field_place_of(d.bin.lhs)};
                       place && !is_undefined(d.bin.rhs)) {
                owe(*place, state);
                write_field(*place, state);
                note_partly(inst, *place, state);
                settle_stored(d.bin.lhs, d.bin.rhs, state);
            } else if (place && holds_drop(d.bin.lhs)) {
                // The store dropped the field, so nothing is left there to drop again
                empty_field(*place, inst, state);
            }
            return state;
        case tag::ref_of:
        case tag::address_of: {
            auto       rec{a_.record(inst)};
            const auto target{*rec.ref_field()};
            const auto binding{tracked(target)};
            const bool writable{(rec.u32_field() & (flags::MUT | flags::LENIENT)) != 0};
            if (binding && writable) { fill(*binding, state); }
            if (const auto place{binding ? stdx::none : field_place_of(target)}) {
                lend_field(*place, inst, writable, state);
            }
            return state;
        }
        case tag::slice: {
            auto       rec{a_.record(inst)};
            const auto target{*rec.ref_field()};
            if (const auto binding{tracked(target)}) { fill(*binding, state); }
            if (const auto place{field_place_of(target)}) { lend_field(*place, inst, true, state); }
            return state;
        }
        case tag::asm_expr: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                rec.skip_str();
                if (const auto binding{tracked(*rec.ref_field())}) { state[*binding] = {}; }
            }
            return state;
        }
        case tag::closure:    check_kept_captures(inst); return capture(inst, std::move(state));
        case tag::call:       settle_released(inst, state); return state;
        case tag::field_call: {
            auto called{reads_first(inst) ? flow_state{std::move(state)}
                                          : call_method(inst, std::move(state))};
            if (called) { settle_released(inst, *called); }
            return called;
        }
        case tag::break_to:
            leave(breaks_, *as_inst(d.bin.lhs), std::move(state));
            return stdx::none;
        case tag::repeat:
            leave(repeats_, *as_inst(d.un.operand), std::move(state));
            return stdx::none;
        case tag::ret:
        case tag::ret_residual:
        case tag::unreachable:    return stdx::none;
        case tag::block:
        case tag::block_comptime: {
            auto rec{a_.record(inst)};
            rec.skip_str();
            comptime_depth_ += t == tag::block_comptime ? 1 : 0;
            auto out{walk(rec.body_field(), std::move(state))};
            comptime_depth_ -= t == tag::block_comptime ? 1 : 0;
            return join(std::move(out), take(breaks_, inst));
        }
        case tag::condbr:
        case tag::condbr_comptime: {
            auto rec{a_.record(inst)};
            // Each turn of an `unroll` decides again, and the last one doesn't speak for the rest
            const auto cond{*rec.ref_field()};
            const auto known{every_turn_ && unrolling_ > 0
                                 ? stdx::none
                                 : known_condition(cond, t == tag::condbr_comptime)};
            const auto then_body{rec.body_field()};
            const auto else_body{rec.body_field()};
            auto       out{known == false ? flow_state{} : walk(then_body, state)};
            return join(std::move(out), known == true ? flow_state{} : walk(else_body, state));
        }
        case tag::unwrap_branch: {
            auto       rec{a_.record(inst)};
            const auto tested{*rec.ref_field()};
            const bool borrowed{a_.stays_where_it_is(tested)};
            const auto payload{rec.body_field()};
            const auto residual{rec.body_field()};
            for (const auto body : {payload, residual}) {
                check_captured_copies(body, [&](inst_id) { return borrowed; });
            }
            auto out{walk(payload, state)};
            return join(std::move(out), walk(residual, state));
        }
        case tag::eval_branch: {
            auto       rec{a_.record(inst)};
            const auto comptime_body{rec.body_field()};
            const auto runtime_body{rec.body_field()};
            return walk(comptime_depth_ > 0 ? comptime_body : runtime_body, std::move(state));
        }
        case tag::release: {
            auto       rec{a_.record(inst)};
            const auto body{rec.body_field()};
            const auto owned{released_by(body)};
            // Whoever took the value on every path here releases it now
            const bool gone{owned && state[*owned].moved && state[*owned].is == status::UNDEFINED};
            if (gone) {
                skipped_.insert(inst);
                return state;
            }
            skipped_.erase(inst);
            return walk(body, std::move(state));
        }
        case tag::loop:     return loop(inst, std::move(state));
        case tag::for_iter: return for_loop(inst, std::move(state));
        case tag::match:    return match(inst, std::move(state));
        default:            break;
        }

        // Any other body an instruction holds may run or not, such as the right side of an `and`
        flow_state out{state};
        each_operand(
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> nested) {
                out = join(std::move(out), walk(nested, state));
            });
        return out;
    }

    // Whether a body that ran at compile time ran `cancel`, of which nothing is known otherwise
    [[nodiscard]] auto ran(gsl::span<const inst_id> cancel) const -> bool {
        return !evaluated_ ||
               std::ranges::any_of(cancel, [&](inst_id inst) { return a_.values_.contains(inst); });
    }

    // Marks the frame of this body when stopping it runs `cancel`, a `defer` in which waits
    auto note_late_stop(gsl::span<const inst_id> cancel) -> void {
        if (evaluated_ || !a_.fn_ || !a_.fn_->generator || !waits_in(cancel)) { return; }
        a_.fn_->generator->frame->get_data().as<types::frame_t>().storage->stops_late = true;
    }

    // A wait inside a `defer` is one that dropping the frame would have to finish
    auto note_deferred_waits(gsl::span<const inst_id> body) -> void {
        if (evaluated_ || !a_.fn_ || !a_.fn_->generator) { return; }
        for (const auto inst : body) {
            if (mod_.tag_of(inst) == tag::await_future && a_.values_.contains(inst) &&
                mod_.defer_holding(inst) && may_wait(*a_.record(inst).ref_field())) {
                a_.fn_->generator->frame->get_data().as<types::frame_t>().storage->stops_late =
                    true;
                return;
            }
            each_operand(
                inst,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) { note_deferred_waits(nested); });
        }
    }

    // Whether awaiting `future` could wait, which ending a stream that stops at once doesn't
    [[nodiscard]] auto may_wait(ref future) const -> bool {
        const auto type{a_.type_owned(future)};
        const auto n{type ? a_.comp_.nominal_of(*type) : stdx::none};
        const auto st{type ? type->get_data().as_opt<types::struct_t>() : stdx::none};
        if (!n || !st || !a_.comp_.is_prelude_source(*n->owner)) { return true; }
        const auto refers{[](const auto& field) {
            return field && field->get_kind() == types::type_kind::REFERENCE;
        }};
        const auto ended{std::ranges::find_if(st->fields, refers)};
        return ended == st->fields.end() || must_release(*types::pointee_of(**ended));
    }

    [[nodiscard]] auto waits_in(gsl::span<const inst_id> body) const -> bool {
        return std::ranges::any_of(body, [&](inst_id inst) {
            if (mod_.tag_of(inst) == tag::await_future) {
                return may_wait(*a_.record(inst).ref_field());
            }
            bool waits{false};
            each_operand(
                inst,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) { waits = waits || waits_in(nested); });
            return waits;
        });
    }

    // The one local that `body` hands on, none when it hands on another or a part of one too
    [[nodiscard]] auto released_by(gsl::span<const inst_id> body) -> stdx::option<usize> {
        stdx::option<usize> owned;
        bool                only{true};
        const auto look{[&](this const auto& self, gsl::span<const inst_id> insts) -> void {
            for (const auto inst : insts) {
                const auto t{mod_.tag_of(inst)};
                const bool hands_on{t == tag::await_future ||
                                    (t == tag::field_call && takes_by_value(inst))};
                const auto taken{t == tag::move ? stdx::option<ref>{mod_.data_of(inst).un.operand}
                                 : hands_on     ? a_.record(inst).ref_field()
                                                : stdx::none};
                const auto from{taken ? as_inst(*taken) : stdx::none};
                const bool place{from && (names_value(*taken) || tracks_alloc(*taken) ||
                                          mod_.tag_of(*from) == tag::field_ptr ||
                                          mod_.tag_of(*from) == tag::field_val)};
                if (place && (t == tag::move || lends_move_only(*taken))) {
                    const auto binding{tracked(*taken)};
                    only  = only && binding && (!owned || *owned == *binding);
                    owned = binding;
                }
                each_operand(inst, [](ref) {}, self);
            }
        }};
        look(body);
        return only ? owned : stdx::none;
    }

    // Reports the operands that name a moved binding, or read an immutable one that holds nothing
    auto check_uses(inst_id inst, bindings& state) -> void {
        settle_part(inst, state);
        const auto t{mod_.tag_of(inst)};
        const auto assigned{t == tag::store ? tracked(mod_.data_of(inst).bin.lhs) : stdx::none};
        each_operand(
            inst,
            [&](ref r) {
                const auto binding{tracked(r)};
                if (r == handed_on_) { return; }
                if (const auto made{as_inst(r)}; made && exiting_.contains(*made)) { return; }
                if (!binding || binding == assigned || state[*binding].is == status::DEFINED) {
                    return;
                }
                if (state[*binding].moved) { return use_after_move(*binding, inst, state); }
                if (state[*binding].holed && reaches_whole(t)) {
                    return read(*binding, inst, state);
                }

                // A `let mut` is read through a load, and what else names it only borrows it
                const bool viewed{t == tag::for_iter && views(inst, r)};
                const bool by_value{mod_.tag_of(*as_inst(r)) != tag::alloc_mut &&
                                    (viewed || (!uses_place_only(t) && t != tag::field_call))};
                if (by_value) { read(*binding, inst, state); }
            },
            [](auto) {});
        check_copies(inst, state);
        // A pack handed on, by `vs...` or as a tuple, is dropped by whoever has it then
        each_operand(
            inst,
            [&](ref r) {
                const auto pack{is_pack(r) ? tracked(r) : stdx::none};
                if (pack && takes_pack(inst, r)) {
                    state[*pack] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                }
            },
            [](auto) {});
    }

    // Whether `store` gives a `|mut x|` its value, which has no other name to be used by
    [[nodiscard]] auto fills_mut_capture(inst_id store) const -> bool {
        const auto& d{mod_.data_of(store)};
        const auto  slot{as_inst(d.bin.lhs)};
        const auto  bound{as_inst(d.bin.rhs)};
        return slot && bound && mod_.tag_of(*slot) == tag::alloc_mut &&
               mod_.tag_of(*bound) == tag::bind &&
               a_.record(*slot).str_field() == a_.record(*bound).str_field();
    }

    // A by-value use of a move-only binding that isn't a `move` hands it on or copies it
    auto check_copies(inst_id inst, bindings& state) -> void {
        const auto t{mod_.tag_of(inst)};
        if (t >= tag::cmp_eq && t <= tag::cmp_ge) { return; }
        if (t == tag::field_val || t == tag::elem_val) {
            if (move_only(inst_ref(inst)) && !only_lent(inst_ref(inst))) { check_part_copy(inst); }
            return;
        }
        // `*p` read by value copies what `p` points at, which stays where it is
        const bool reads_through{t == tag::deref &&
                                 (mod_.data_of(inst).un.aux & flags::DEREF_PLACE) == 0};
        if (reads_through && move_only(inst_ref(inst)) && !only_lent(inst_ref(inst))) {
            // A `for` that borrows each item walks `*p` where it is
            const auto walked{loop_use(inst_ref(inst), rest_)};
            if (walked == load_use::NONE || walked == load_use::WRITE) { return; }
            return copy(inst, ref{}, inst_ref(inst));
        }
        // `@field(x, name)` read by value copies the field out, as `x.name` does
        if (reads_field_by_name(inst) && move_only(inst_ref(inst)) && !used_as_place(inst) &&
            !only_lent(inst_ref(inst))) {
            return copy(inst, ref{}, inst_ref(inst));
        }
        if (t == tag::move || (uses_place_only(t) && t != tag::for_iter)) { return; }
        if (t == tag::closure) { return check_capture_copies(inst); }
        if (t == tag::for_iter) { return check_iterated_copies(inst); }
        if (t == tag::store && fills_mut_capture(inst)) { return; }
        const auto assigned{t == tag::store ? mod_.data_of(inst).bin.lhs : ref{}};
        const auto receiver{t == tag::field_call ? *a_.record(inst).ref_field() : ref{}};
        const auto callee{t == tag::call ? *a_.record(inst).ref_field() : ref{}};
        each_operand(
            inst,
            [&](ref r) {
                if (r == assigned || r == callee || r == handed_on_ || !move_only(r)) { return; }
                if (is_pack(r)) { return; }
                if (names_capture(r)) {
                    // What a load reads is judged where the load is used
                    // A test copies only what its captures take by value, which is judged there
                    const bool tests{t == tag::match || t == tag::unwrap_branch};
                    const bool lent{tests || t == tag::load || r == receiver ||
                                    t == tag::await_future ||
                                    (t == tag::builtin && reads_tag_only(inst, r)) ||
                                    a_.borrowed_args_.contains(analyzer::borrowed_key(inst, r))};
                    if (!lent) { copy(inst, r, r); }
                    return;
                }
                if (!names_value(r)) { return; }
                // A hidden binding a destructuring made is taken apart once, piece by piece
                const auto name{a_.record(*as_inst(r)).str_field()};
                if (name.empty() || is_hidden(name)) { return; }
                if (r == receiver || t == tag::await_future) { return; }
                if (a_.borrowed_args_.contains(analyzer::borrowed_key(inst, r))) { return; }
                if (leaves_with(inst, r) || returned_.contains(inst)) {
                    // A value handed on twice, as in `return .{ x, x }`, is copied the second time
                    const auto binding{*tracked(r)};
                    if (state[binding].moved && state[binding].cause == inst) {
                        return copy(inst, r, r);
                    }
                    state[binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                    return;
                }
                if (const auto binding{hands_on_unmarked(r) ? tracked(r) : stdx::none}) {
                    state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                    return;
                }
                copy(inst, r, r);
            },
            [](auto) {});
    }

    // A field or an element read by value out of a binding, which copies it where it stays
    auto check_part_copy(inst_id inst) -> void {
        if (!move_only(inst_ref(inst))) { return; }
        const auto object_of{[&](inst_id part) {
            return mod_.tag_of(part) == tag::elem_val ? mod_.data_of(part).bin.lhs
                                                      : *a_.record(part).ref_field();
        }};

        // The innermost read of a chain is the one reported
        auto from{object_of(inst)};
        if (const auto inner{as_inst(from)}; inner && reported_.contains(*inner)) { return; }
        while (const auto part{as_inst(from)}) {
            const auto t{mod_.tag_of(*part)};
            if (t != tag::field_val && t != tag::elem_val && t != tag::field_ptr) { break; }
            from = object_of(*part);
        }
        if (names_capture(from)) { return copy(inst, from, inst_ref(inst)); }

        // A hidden binding a destructuring made is taken apart once, piece by piece
        const bool written{as_inst(from) && !is_hidden(a_.record(*as_inst(from)).str_field())};
        if (written && (names_value(from) || tracks_alloc(from))) {
            pending_part_.emplace(inst, from);
        }
    }

    // Leaving with a part of a binding hands the whole binding on, and any other use copies it
    auto settle_part(stdx::option<inst_id> next, bindings& state) -> void {
        if (!pending_part_) { return; }
        const auto [part, root]{*std::exchange(pending_part_, stdx::none)};
        const auto binding{tracked(root)};
        const bool leaves{returned_.contains(part) || (next && leaves_with(*next, inst_ref(part)))};
        if (binding && (leaves || hands_on_unmarked(inst_ref(part))) &&
            holds_drop(inst_ref(part))) {
            return leave_with_part(part, root, state);
        }
        if (binding && leaves) {
            state[*binding] = {.is = status::UNDEFINED, .cause = part, .moved = true};
            return;
        }
        copy(part, ref{}, inst_ref(part));
    }

    // A `for` that takes its items by value copies each one out of the binding it walks
    auto check_iterated_copies(inst_id inst) -> void {
        using enum ast::type_modifier::modifier;
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        for (const auto bound : rec.body_field()) {
            if (mod_.tag_of(bound) != tag::bind) { break; }
            auto how{a_.record(bound)};
            how.skip_str();
            const auto slot{how.u32_field()};
            const auto by{static_cast<ast::type_modifier::modifier>(how.u32_field())};
            const bool borrows{by == REF || by == MUT_REF || by == PTR || by == MUT_PTR};
            if (borrows || slot >= iterables.size()) { continue; }
            const auto walked{iterables[slot]};
            // One walked through its `view` keeps its items, each of which is copied out of it
            if (views(inst, walked)) {
                const auto item{a_.type_held(inst_ref(bound))};
                if (item && move_only_type(*item)) {
                    copy_of(bound, ref{}, *item, capture_by_reference(bound));
                }
                continue;
            }
            if ((names_value(walked) || names_capture(walked)) && move_only(walked)) {
                copy(bound, walked, walked, capture_by_reference(bound));
                continue;
            }

            // Each item behind a slice or a reference is copied out of what it views
            auto       type{a_.type_owned(walked)};
            const bool lent{type && type->get_kind() == types::type_kind::REFERENCE};
            if (lent) { type = types::pointee_of(*type); }
            const auto slice{type ? type->get_data().as_opt<types::slice>() : stdx::none};
            const auto array{lent ? type->get_data().as_opt<types::array>() : stdx::none};
            if (!slice && !array) { continue; }
            const auto& item{slice ? slice->underlying : array->underlying};
            if (move_only_type(item)) { copy_of(bound, ref{}, item, capture_by_reference(bound)); }
        }
    }

    // A closure copies what it captures by value, and only borrows the rest
    auto check_capture_copies(inst_id inst) -> void {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto captured{*rec.ref_field()};
            const auto how{rec.u32_field()};
            rec.skip_str();
            const bool borrows{(how & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED)) != 0};
            if (!borrows && names_capture(captured) && move_only(captured)) {
                copy(inst, captured, captured);
            }
            if (!borrows && names_value(captured) && move_only(captured)) {
                copy(inst, captured, captured, capture_fixes(inst, captured));
            }
        }
    }

    // The two ways out of copying `captured` into a closure: give it away, or lend it
    [[nodiscard]] auto capture_fixes(inst_id closure, ref captured) const
        -> std::vector<diagnostic_fix> {
        const auto  func{as_inst(*a_.record(closure).ref_field())};
        const auto  node{func ? mod_.src_of(*func).as_opt<ast::node_id>() : stdx::none};
        const auto& tree{a_.u_.source->ast};
        const auto  fn{node ? tree.get_as_opt<ast::function_expr>(*node) : stdx::none};
        if (!fn || !fn->body) { return {}; }

        const auto name{a_.record(*as_inst(captured)).str_field()};
        const auto listed{std::ranges::find_if(fn->captures, [&](const auto& entry) {
            return tree.get_as<ast::identifier_expr>(entry.name).name == name;
        })};
        const auto edit{[&](const std::string& entry) {
            return listed != fn->captures.end() ? sema::copy_capture_edit(tree, *listed, entry)
                                                : sema::add_capture_edit(tree, *fn, entry);
        }};
        return {
            {.title = fmt::format("Move '{0}' into the closure with 'move {0}'", name),
             .edits = {edit(fmt::format("move {}", name))}},
            {.title = fmt::format("Borrow '{0}' with '&{0}'", name),
             .edits = {edit(fmt::format("&{}", name))}},
        };
    }

    // The name `from` has when it is a `move x` capture, which the closure owns
    [[nodiscard]] auto taken_capture(ref from) const -> stdx::option<std::string_view> {
        if (!names_capture(from) || !a_.fn_) { return stdx::none; }
        const auto& tree{a_.u_.source->ast};
        const auto  used{mod_.src_of(*as_inst(from)).as_opt<ast::node_id>()};
        const auto  node{mod_.src_of(a_.fn_->func).as_opt<ast::node_id>()};
        const auto  name{used ? tree.get_as_opt<ast::identifier_expr>(*used) : stdx::none};
        const auto  fn{node ? tree.get_as_opt<ast::function_expr>(*node) : stdx::none};
        if (!name || !fn) { return stdx::none; }
        const bool taken{std::ranges::any_of(fn->captures, [&](const auto& entry) {
            using enum ast::closure_capture::mode;
            return (entry.how == MOVE || entry.how == MOVE_OWNED) &&
                   tree.get_as<ast::identifier_expr>(entry.name).name == name->name;
        })};
        return taken ? stdx::option<std::string_view>{name->name} : stdx::none;
    }

    [[nodiscard]] static auto is_hidden(std::string_view name) -> bool {
        return name.empty() || name.starts_with("__ghoti");
    }

    [[nodiscard]] auto takes_by_value(inst_id call) const -> bool {
        const auto how{a_.receiver_uses_.find(call)};
        return how != a_.receiver_uses_.end() && how->second == ast::type_modifier::modifier::VALUE;
    }

    // Reports a copy of the move-only value `value`, read from `from`, at `at`
    auto copy(inst_id at, ref from, ref value, std::vector<diagnostic_fix> fixes = {}) -> void {
        copy_of(at, from, *a_.type_owned(value), std::move(fixes));
    }

    // A `&T` given where a move-only `T` is wanted copies it out of where it stays
    auto check_implicit_reads() -> void {
        for (usize i{0}; i < a_.implicit_reads_.size(); ++i) {
            const auto [at, type]{a_.implicit_reads_[i]};
            const bool again{std::ranges::any_of(
                gsl::span{a_.implicit_reads_}.first(i), [&](const auto& before) {
                    return same_node(before.at, at) && move_only_type(*before.type);
                })};
            if (!again && move_only_type(*type)) { report_copy(at, ref{}, *type, {}); }
        }
    }

    // Reports a copy of a move-only `type`, read from `from`, at `at`
    auto
    copy_of(inst_id at, ref from, const types::type& type, std::vector<diagnostic_fix> fixes = {})
        -> void {
        if (reported_.insert(at).second) {
            report_copy(mod_.src_of(at), from, type, std::move(fixes));
        }
    }
    auto report_copy(const source&               at,
                     ref                         from,
                     const types::type&          type,
                     std::vector<diagnostic_fix> fixes) -> void {
        // The prelude is what hands values on for the rest, as `std.mem.replace` does
        if (a_.comp_.is_prelude_source(a_.u_)) { return; }
        const auto& ctx{a_.comp_.ctx()};
        const auto  shown{ctx.type_display_name(type)};
        const auto  path{types::move_only_path(marked_, type)};
        const auto  root{types::move_only_root(marked_, type)};
        const auto  held{path.empty() || !root ? std::string{}
                                               : fmt::format(", since it holds a '{}' in `{}`",
                                                             ctx.type_display_name(*root),
                                                             path)};
        // A `mut` field is what makes an unmarked struct move-only
        const auto& owner{root ? *root : type};
        const auto  mut_field{[&] -> stdx::option<std::string_view> {
            const auto st{owner.get_data().as_opt<types::struct_t>()};
            if (!st || marked_.contains(&owner)) { return stdx::none; }
            for (usize i{0}; i < st->field_names.size(); ++i) {
                if (st->is_field_mutable(i)) { return st->field_names[i]; }
            }
            return stdx::none;
        }()};
        const auto  why{!mut_field ? held
                        : held.empty()
                            ? fmt::format(", since its field `{}` is `mut`", *mut_field)
                            : fmt::format("{}, whose field `{}` is `mut`", held, *mut_field)};

        const auto source_inst{as_inst(from)};
        const bool whole{source_inst && (names_value(from) || tracks_alloc(from))};

        // A type parameter is copied only where `Copy` is among its bounds
        if (root && root->get_kind() == types::type_kind::STAND_IN) {
            const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(*root)};
            const auto generic{info ? info->generic : std::string_view{}};
            const auto bound{ctx.type_display_name(*root)};
            DISCARD(bounded_bodies{a_}.exceeds_bounds(
                *root,
                whole ? fmt::format("'{0}' copies '{1}' here, but nothing bounds '{2}' by "
                                    "`Copy`; hand it on with `move {1}`, or pass a reference "
                                    "to it",
                                    generic,
                                    a_.record(*source_inst).str_field(),
                                    bound)
                      : fmt::format("'{}' copies a '{}' out of where it is, but nothing bounds "
                                    "'{}' by `Copy`; take it with `std.mem.replace`, or use it "
                                    "through a reference",
                                    generic,
                                    shown,
                                    bound),
                at,
                std::string{"builtin.Copy"}));
            return;
        }
        const auto kept{taken_capture(from)};
        const auto message{
            kept    ? fmt::format("This takes a '{0}' out of '{1}', which the closure captured and "
                                  "may be called again to use; lend it as `&{1}` or `&mut {1}`, "
                                  "or capture an `Option` and take the value with "
                                  "`std.mem.replace`",
                                  shown,
                                  *kept)
            : whole ? fmt::format("'{0}' is copied here, but '{1}' is move-only{2}; hand it over "
                                  "with `move {0}`, or pass a reference to it",
                                  a_.record(*source_inst).str_field(),
                                  shown,
                                  why)
                    : fmt::format("This copies a '{}' out of where it is, but it is move-only{}; "
                                  "take it with `std.mem.replace`, or use it through a reference",
                                  shown,
                                  why)};

        // A copy inside a generic is the mistake of whoever made the instance with this type
        const auto made{drops{a_}.first_use()};
        if (made && made->u.get() != &a_.u_) {
            // A call that passes the value by value is told so there, which says it better
            if (a_.comp_.reported_at(
                    *made->u, made->src, sema::error::MOVE_ONLY_COPY, COPY_MADE_HERE)) {
                return;
            }
            DISCARD(a_.comp_.report(*made->u,
                                    made->src,
                                    sema::error::MOVE_ONLY_COPY,
                                    message,
                                    a_.comp_.located_note(a_.u_, at, std::string{COPY_MADE_HERE})));
            return;
        }
        DISCARD(a_.comp_.report(
            a_.u_, at, sema::error::MOVE_ONLY_COPY, message, stdx::none, std::move(fixes)));
    }

    [[nodiscard]] auto name_of(usize binding) const -> std::string_view {
        return a_.record(order_[binding]).str_field();
    }

    // The `return`, `?` or cancelled `.await` that `body` leaves by, or that of the body it is in
    [[nodiscard]] auto exit_of(gsl::span<const inst_id> body) const -> stdx::option<inst_id> {
        if (body.empty()) { return exit_; }
        if (mod_.tag_of(body.front()) == tag::cancel_residual) { return body.front(); }
        const auto t{mod_.tag_of(body.back())};
        return t == tag::ret || t == tag::ret_residual ? stdx::option<inst_id>{body.back()} : exit_;
    }

    // Where the failing path being walked leaves the function, to name in an error
    [[nodiscard]] auto failing_exit() const -> std::string {
        if (!exit_) { return {}; }
        const auto t{mod_.tag_of(*exit_)};
        return fmt::format(" at the `{}` on line {}",
                           t == tag::ret            ? "return"
                           : t == tag::ret_residual ? "?"
                                                    : ".await",
                           a_.comp_.location_of(a_.u_, mod_.src_of(*exit_)).one_based().line);
    }

    // Reports a move whose binding a pending `defer` uses at `at`, or excuses one that can't run
    auto moved_under_defer(usize binding, inst_id at, const binding_state& held) -> bool {
        const auto name{name_of(binding)};
        // A `return` that hands the binding on succeeded where its `errdefer`s would have run
        const auto deferred{mod_.defer_holding(at)};
        const bool on_failure{deferred &&
                              deferred->get_kind() == ast::node_kind::ERRDEFER_STATEMENT};
        if (!deferred || (on_failure && returned_.contains(*held.cause))) { return on_failure; }

        // A pending `defer` runs after the move, against a binding that holds nothing
        if (!reported_.insert(*held.cause).second) { return true; }
        const auto note{fmt::format("this still uses '{}' when it runs", name)};
        DISCARD(a_.comp_.report(
            a_.u_,
            mod_.src_of(*held.cause),
            sema::error::MOVE_UNDER_DEFER,
            on_failure
                ? fmt::format("'{0}' is moved while an `errdefer` that uses it is pending, and "
                              "the function may still fail{1}; move '{0}' after everything "
                              "that can fail, or have the `errdefer` do nothing but release it",
                              name,
                              failing_exit())
                : fmt::format("'{0}' is moved while a `defer` that uses it is pending, and "
                              "a `defer` always runs; use an `errdefer` to release '{0}' only when "
                              "the function fails",
                              name),
            a_.comp_.located_note(a_.u_, source{*deferred}, note)));
        return true;
    }

    auto use_after_move(usize binding, inst_id at, bindings& state) -> void {
        const auto held{state[binding]};
        state[binding] = {};
        const auto name{name_of(binding)};
        const auto move_src{mod_.src_of(*held.cause)};

        // A bounded body's receiver moves only since nothing says its type can be copied
        const auto whole{inst_ref(order_[binding])};
        const auto type{a_.type_owned(whole)};
        const auto root{type ? types::move_only_root(marked_, *type) : stdx::none};
        if (root && root->get_kind() == types::type_kind::STAND_IN &&
            mod_.tag_of(*held.cause) == tag::field_call) {
            return copy_of(at, whole, *type);
        }
        if (moved_under_defer(binding, at, held)) { return; }

        if (!reported_.insert(at).second) { return; }
        const auto message{held.is == status::UNDEFINED
                               ? fmt::format("'{}' is used here after it was moved", name)
                               : fmt::format("'{}' is used here, but some paths to this use "
                                             "moved it",
                                             name)};
        DISCARD(a_.comp_.report(
            a_.u_,
            mod_.src_of(at),
            sema::error::READ_OF_UNDEFINED,
            message,
            a_.comp_.located_note(a_.u_, move_src, fmt::format("'{}' is moved here", name))));
    }

    // An index Sema knows before the program runs, which a loop capture or a mutable local never is
    [[nodiscard]] auto constant_index(ref index) const -> stdx::option<usize> {
        if (index == to_ref(well_known::zero_usize)) { return usize{0}; }
        if (index == to_ref(well_known::one_usize)) { return usize{1}; }
        const auto inst{as_inst(index)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end() || varies(index)) { return stdx::none; }
        const auto known{a_.comptime_value(held->second)};
        const auto value{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
        const auto wide{value ? value->to_u128() : stdx::none};
        if (!wide || *wide > std::numeric_limits<usize>::max()) { return stdx::none; }
        return static_cast<usize>(*wide);
    }

    // Whether a value is computed from a capture, or in a body that ran at compile time from a
    // local's load, of which Sema holds only the last value
    [[nodiscard]] auto varies(ref value) const -> bool {
        ankerl::unordered_dense::set<inst_id> seen;
        std::vector<ref>                      pending{value};
        while (!pending.empty()) {
            const auto inst{as_inst(pending.back())};
            pending.pop_back();
            if (!inst || !seen.insert(*inst).second) { continue; }
            const auto t{mod_.tag_of(*inst)};
            if (t == tag::bind || (evaluated_ && t == tag::load)) { return true; }
            each_operand(*inst, [&](ref r) { pending.emplace_back(r); }, [](auto) {});
        }
        return false;
    }

    // A part of a tracked binding, reached through a chain of field and element places
    [[nodiscard]] auto field_place_of(ref r) const -> stdx::option<field_place> {
        field_path path;
        auto       at{r};
        for (auto inst{as_inst(at)}; inst; inst = as_inst(at)) {
            const auto t{mod_.tag_of(*inst)};
            if (t != tag::field_ptr && t != tag::field_val && t != tag::elem_ptr) { break; }
            auto rec{a_.record(*inst)};
            at = *rec.ref_field();
            if (t != tag::elem_ptr) {
                path.emplace_back<path_step>({.field = rec.str_field()});
            } else {
                path.emplace_back<path_step>({.index = constant_index(*rec.ref_field())});
            }
        }
        const auto binding{tracked(at)};
        if (path.empty() || !binding) { return stdx::none; }
        std::ranges::reverse(path);
        return field_place{.binding = *binding, .path = std::move(path)};
    }

    // Notes the arrays with an item that some call releases on its own, now every local is tracked
    auto note_released_items(gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            const auto t{mod_.tag_of(inst)};
            if (is_nested_declaration(t)) { continue; }
            if (t == tag::store) { note_indexed_write(mod_.data_of(inst).bin.lhs); }
            if (t == tag::call || t == tag::field_call) {
                for (const auto released : drops{a_}.released_by(inst)) {
                    const auto place{field_place_of(released)};
                    if (!place || std::ranges::none_of(place->path, [](const path_step& step) {
                            return step.index.has_value();
                        })) {
                        continue;
                    }
                    note_indexed_write(released);
                    released_items_.insert(place->binding);
                }
            }
            each_operand(
                inst,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) { note_released_items(nested); });
        }
    }

    // Notes each array an element write reaches, by whether its index is known
    auto note_indexed_write(ref target) -> void {
        const auto place{field_place_of(target)};
        if (!place) { return; }
        for (usize i{0}; i < place->path.size(); ++i) {
            const auto& step{place->path[i]};
            if (!step.index && !step.runtime_index()) { continue; }
            const field_path array{place->path.begin(),
                                   place->path.begin() + static_cast<isize>(i)};
            auto& arrays{step.index ? indexed_[place->binding] : runtime_indexed_[place->binding]};
            if (!std::ranges::contains(arrays, array)) { arrays.emplace_back(array); }
        }
    }

    // How a binding's leaves are numbered, empty for one tracked whole
    [[nodiscard]] auto layout_of(usize binding) -> const layout& {
        const auto [found, fresh]{layouts_.try_emplace(binding)};
        if (!fresh) { return found->second; }
        const auto type{a_.type_owned(inst_ref(order_[binding]))};
        field_path at;
        if (!type || !splits(binding, *type, at) || !lay_out(binding, *type, at, found->second)) {
            found->second.clear();
        }
        return found->second;
    }

    // What an array or a vector is made of
    struct elements {
        gsl::not_null<const types::type*> type;
        stdx::option<usize>               len;
    };

    [[nodiscard]] static auto elements_of(const types::type& type) -> stdx::option<elements> {
        if (const auto arr{type.get_data().as_opt<types::array>()}) {
            return elements{.type = &arr->underlying, .len = arr->len.known()};
        }
        if (const auto vec{type.get_data().as_opt<types::vector>()}) {
            return elements{.type = &vec->underlying, .len = vec->len.known()};
        }
        return stdx::none;
    }

    // Whether the part at `at` is tracked by its parts rather than whole
    [[nodiscard]] auto splits(usize binding, const types::type& type, const field_path& at) const
        -> bool {
        if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
            return !st->fields.empty() && st->field_names.size() == st->fields.size();
        }
        if (!elements_of(type)) { return false; }
        // Only an array every write reaches at a known index is tracked by its elements
        const auto noted{[&](const auto& arrays) {
            const auto found{arrays.find(binding)};
            return found != arrays.end() && std::ranges::contains(found->second, at);
        }};
        return noted(indexed_) && !noted(runtime_indexed_);
    }

    // Lays out the part at `at` as the next of `out`, none when a field's type is unresolved
    [[nodiscard]] auto
    lay_out(usize binding, const types::type& type, field_path& at, layout& out) const
        -> stdx::option<usize> {
        const auto part{out.size()};
        out.emplace_back();
        if (!splits(binding, type, at)) {
            out[part].whole_array = elements_of(type).has_value();
            return part;
        }

        if (const auto arr{elements_of(type)}) {
            at.emplace_back<path_step>({.index = usize{0}});
            const auto element{lay_out(binding, *arr->type, at, out)};
            at.pop_back();
            if (!element) { return stdx::none; }
            // Too many leaves to number, or an unknown count of them, is an array tracked whole
            const auto each{out[*element].size};
            const auto len{arr->len};
            if (!len || (each != 0 && *len > std::numeric_limits<usize>::max() / each)) {
                out.resize(part + 1);
                out[part].whole_array = true;
                return part;
            }
            out[part].element = element;
            out[part].len     = *len;
            out[part].size    = *len * each;
            return part;
        }

        const auto& st{type.get_data().as<types::struct_t>()};
        usize       size{0};
        for (usize i{0}; i < st.fields.size(); ++i) {
            if (!st.fields[i]) { return stdx::none; }
            at.emplace_back<path_step>({.field = st.field_names[i]});
            const auto field{lay_out(binding, *st.fields[i], at, out)};
            at.pop_back();
            if (!field) { return stdx::none; }
            out[part].fields.emplace_back<part_layout::field_entry>(
                {st.field_names[i], *field, size});
            size += out[*field].size;
        }
        out[part].size = size;
        return part;
    }

    // The leaves at or under `path`, and with `partly` also the leaf `path` is a part of
    [[nodiscard]] auto leaves_at(usize binding, const field_path& path, bool partly) -> field_set {
        const auto& parts{layout_of(binding)};
        if (parts.empty()) { return {}; }
        usize part{0};
        usize first{0};
        for (const auto& step : path) {
            const auto& at{parts[part]};
            // A step into a leaf reads part of it, but writing part of it writes nothing
            if (at.fields.empty() && !at.element) {
                if (!partly || at.whole_array) { return {}; }
                return field_set::of({first, first + at.size});
            }
            if (!step.field.empty()) {
                const auto field{
                    std::ranges::find(at.fields, step.field, &part_layout::field_entry::name)};
                // Not a field the value holds, such as an array's `len`
                if (field == at.fields.end()) { return {}; }
                part = field->part;
                first += field->offset;
                continue;
            }
            if (!at.element) { return {}; }
            // A runtime index may read any element, and writes none that is known
            if (!step.index) {
                return partly ? field_set::of({first, first + at.size}) : field_set{};
            }
            if (*step.index >= at.len) { return {}; }
            first += *step.index * parts[*at.element].size;
            part = *at.element;
        }
        return field_set::of({first, first + parts[part].size});
    }

    [[nodiscard]] auto all_leaves(usize binding) -> field_set {
        const auto& parts{layout_of(binding)};
        return parts.empty() ? field_set{} : field_set::of({0, parts.front().size});
    }

    // The leaves of the part at `path`, those of a binding tracked whole being all it could have
    [[nodiscard]] auto owed_leaves(usize binding, const field_path& path) -> field_set {
        if (path.empty() || layout_of(binding).empty()) { return field_set::all(); }
        auto leaves{leaves_at(binding, path, true)};
        return leaves.empty() ? field_set::all() : leaves;
    }

    // Nothing has to release the part at `path` anymore
    auto settle(usize binding, const field_path& path, bindings& state) -> void {
        if (layout_of(binding).empty() && !path.empty()) { return; }
        state[binding].settled.merge(owed_leaves(binding, path));
    }

    // The type of the part at `place`, none for one its type doesn't show
    [[nodiscard]] auto part_type(const field_place& place) const
        -> stdx::option<const types::type&> {
        auto type{a_.type_owned(inst_ref(order_[place.binding]))};
        for (const auto& step : place.path) {
            if (!type) { return stdx::none; }
            if (const auto of{elements_of(*type)}) {
                type = *of->type;
                continue;
            }
            const auto st{type->get_data().as_opt<types::struct_t>()};
            const auto index{st ? index_of(st->field_names, step.field) : stdx::none};
            type = index ? stdx::option<const types::type&>{*st->fields[*index]} : stdx::none;
        }
        return type;
    }

    // The part at `place` holds a value to release again, if it is one that must be
    auto owe(const field_place& place, bindings& state) -> void {
        if (const auto type{part_type(place)}; type && !must_release(*type)) { return; }
        auto& settled{state[place.binding].settled};
        settled = field_set::without(settled, owed_leaves(place.binding, place.path));
    }

    // Whether a `type` holding variant `name` has nothing to release, as `.none` hasn't
    [[nodiscard]] auto owes_nothing(const types::type& type, std::string_view name) const -> bool {
        const auto un{type.get_data().as_opt<types::union_t>()};
        const auto index{un ? index_of(un->field_names, name) : stdx::none};
        return index && (!un->fields[*index] || !must_release(*un->fields[*index]));
    }

    // Whether field `index` of `type` defaults to a variant with nothing to release
    [[nodiscard]] auto defaults_to_nothing(const types::type& type, usize index) const -> bool {
        const auto n{a_.comp_.nominal_of(type)};
        if (!n || n->synthesized) { return false; }
        const auto  defaults{initializers{a_}.field_defaults(*n->type)};
        const auto  body{defaults && index < defaults->size() ? (*defaults)[index].body
                                                              : gsl::span<const inst_id>{}};
        const auto& m{*n->owner->uir};
        const auto  value{!body.empty() && m.tag_of(body.back()) == tag::yield
                              ? as_inst(m.data_of(body.back()).un.operand)
                              : stdx::none};
        if (!value || m.tag_of(*value) != tag::implicit_access) { return false; }
        const auto& field{*type.get_data().as<types::struct_t>().fields[index]};
        return owes_nothing(field, m.string(m.data_of(*value).str));
    }

    // Settles the parts of `type` at `path` that `value` gives nothing to release
    auto settle_given(usize              binding,
                      field_path&        path,
                      const types::type& type,
                      ref                value,
                      bindings&          state) -> void {
        const auto inst{as_inst(value)};
        if (!inst || !must_release(type)) { return; }
        const auto t{mod_.tag_of(*inst)};
        if (t == tag::implicit_access) {
            if (owes_nothing(type, a_.literal_name(enum_literal{*inst}))) {
                settle(binding, path, state);
            }
            return;
        }
        if (t == tag::call) {
            // `.err(e)`, a variant given what it holds
            const auto callee{*a_.record(*inst).ref_field()};
            const auto named{as_inst(callee)};
            if (named && mod_.tag_of(*named) == tag::implicit_access) {
                settle_given(binding, path, type, callee, state);
            }
            return;
        }
        if (t == tag::init_struct) {
            auto rec{a_.record(*inst)};
            rec.skip_ref();
            std::vector<std::pair<std::string_view, ref>> given;
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                const auto name{rec.str_field()};
                given.emplace_back(name, *rec.ref_field());
            }
            if (given.size() == 1 && owes_nothing(type, given.front().first)) {
                return settle(binding, path, state);
            }
            const auto st{type.get_data().as_opt<types::struct_t>()};
            for (usize i{0}; st && i < st->fields.size(); ++i) {
                if (!st->fields[i]) { continue; }
                path.emplace_back<path_step>({.field = st->field_names[i]});
                const auto written{std::ranges::find(
                    given, st->field_names[i], &std::pair<std::string_view, ref>::first)};
                if (written != given.end()) {
                    settle_given(binding, path, *st->fields[i], written->second, state);
                } else if (defaults_to_nothing(type, i)) {
                    settle(binding, path, state);
                }
                path.pop_back();
            }
            return;
        }
        const auto held{a_.values_.find(*inst)};
        const auto known{held == a_.values_.end() ? stdx::none : a_.comptime_value(held->second)};
        if (known) { settle_known(binding, path, type, *known, state); }
    }

    // The same for a value known at compile time
    auto settle_known(usize              binding,
                      field_path&        path,
                      const types::type& type,
                      ip::index          value,
                      bindings&          state) -> void {
        const auto& pool{a_.comp_.constants()};
        if (const auto active{known_as<ip::union_value>(pool, value)}) {
            if (owes_nothing(type, active->active_field)) { settle(binding, path, state); }
            return;
        }
        const auto st{type.get_data().as_opt<types::struct_t>()};
        const auto agg{known_as<ip::aggregate_value>(pool, value)};
        for (usize i{0}; st && agg && i < agg->elements.size() && i < st->fields.size(); ++i) {
            if (!st->fields[i] || !agg->elements[i]) { continue; }
            path.emplace_back<path_step>({.field = st->field_names[i]});
            settle_known(binding, path, *st->fields[i], *agg->elements[i], state);
            path.pop_back();
        }
    }

    // Settles what of the place `target` names the value it is given has nothing to release in
    auto settle_stored(ref target, ref value, bindings& state) -> void {
        if (evaluated_ || a_.comp_.ctx().must_release_types.empty()) { return; }
        const auto type{a_.type_owned(target)};
        const auto whole{tracked(target)};
        auto       place{whole ? field_place{.binding = *whole, .path = {}}
                               : field_place_of(target).value_or(
                                     field_place{.binding = order_.size(), .path = {}})};
        if (!type || place.binding == order_.size()) { return; }
        settle_given(place.binding, place.path, *type, value, state);
    }

    // Settles what the call at `inst` releases, which stays defined
    auto settle_released(inst_id inst, bindings& state) -> void {
        if (evaluated_ || a_.comp_.ctx().must_release_types.empty()) { return; }
        for (const auto released : drops{a_}.released_by(inst)) {
            if (const auto binding{tracked(released)}) {
                settle(*binding, {}, state);
            } else if (const auto place{field_place_of(released)}) {
                settle(place->binding, place->path, state);
            }
        }
    }

    // A closure lends what it captured to each call, so nothing in it could release a value
    auto check_kept_captures(inst_id inst) -> void {
        const auto type{a_.type_owned(inst_ref(inst))};
        const auto closure{type ? type->get_data().as_opt<types::closure_t>() : stdx::none};
        if (!closure) { return; }
        for (const auto& capture : closure->captures) {
            const bool kept{capture.mode == types::capture_mode::VALUE ||
                            capture.mode == types::capture_mode::OWNED};
            if (!kept || !must_release(*capture.captured_type)) { continue; }
            drops{a_}.report_unreleased(
                *capture.captured_type,
                {.made = mod_.src_of(inst), .name = capture.name, .is_captured = true});
        }
    }

    // The parts of a `type` at `at` that must be released, each where it is marked
    auto
    released_parts(const types::type&                                                     type,
                   field_path&                                                            at,
                   bool                                                                   inside,
                   bool                                                                   by_item,
                   std::vector<std::pair<field_path, gsl::not_null<const types::type*>>>& out) const
        -> void {
        if (!must_release(type)) { return; }
        // An array whose items are released one by one is judged by each
        const auto items{by_item ? elements_of(type) : stdx::none};
        if (items && items->len) {
            for (usize i{0}; i < *items->len; ++i) {
                at.emplace_back<path_step>({.index = i});
                released_parts(*items->type, at, false, by_item, out);
                at.pop_back();
            }
            return;
        }
        const auto st{type.get_data().as_opt<types::struct_t>()};
        const bool marked{a_.comp_.ctx().must_release_types.contains(&type)};
        const bool splits{st && st->field_names.size() == st->fields.size() &&
                          std::ranges::none_of(st->fields, [](const auto& field) {
                              return field && field->get_kind() == types::type_kind::FRAME;
                          })};
        // What a union's own method was given may be any variant with something to release
        if (const auto un{type.get_data().as_opt<types::union_t>()}; un && marked && inside) {
            const auto owing{std::ranges::find_if(
                un->fields, [&](const auto& field) { return field && must_release(*field); })};
            if (owing != un->fields.end()) { out.emplace_back(at, &**owing); }
            return;
        }
        if (!splits || (marked && !inside)) {
            if (!marked || !inside) { out.emplace_back(at, &type); }
            return;
        }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { continue; }
            at.emplace_back<path_step>({.field = st->field_names[i]});
            released_parts(*st->fields[i], at, false, by_item, out);
            at.pop_back();
        }
    }

    // Reports what the drop at `site` lets go of that had to be released
    auto check_released(const analyzer::drop_site& site,
                        stdx::option<usize>        binding,
                        const field_path&          path,
                        const binding_state&       held) -> void {
        if (!must_release(*site.type)) { return; }
        if (site.when != analyzer::drop_site::state::ANY) {
            if (site.let_go && reported_.insert(site.local).second) {
                drops{a_}.report_unreleased(*site.let_go, {.made = mod_.src_of(site.local)});
            }
            return;
        }
        std::vector<std::pair<field_path, gsl::not_null<const types::type*>>> parts;
        auto                                                                  at{path};
        const bool own{!site.written && drops{a_}.releases_itself(site.local)};
        released_parts(*site.type, at, own, binding && released_items_.contains(*binding), parts);
        for (const auto& [part, type] : parts) {
            const bool owed{!binding || (verdict_of(*binding, held, part) != verdict::NEVER &&
                                         !held.settled.contains(owed_leaves(*binding, part)))};
            if (!owed) { continue; }
            if (!reported_.insert(binding ? order_[*binding] : site.at).second) { return; }
            const bool named{binding && !a_.temps_.contains(order_[*binding]) &&
                             !is_hidden(name_of(*binding))};
            const auto what{binding ? order_[*binding] : site.at};
            return drops{a_}.report_unreleased(
                *type,
                {.made = mod_.src_of(site.written ? site.at : what),
                 .name = named ? name_of(*binding) : std::string_view{},
                 .exit = named && !site.written ? stdx::option<source>{mod_.src_of(site.at)}
                                                : stdx::none,
                 .is_overwritten = site.written.has_value(),
                 .never_released = binding && held.is == status::DEFINED && held.settled.empty() &&
                                   !released_somewhere(*binding),
                 .part           = named ? spelled(part) : std::string{}});
        }
    }

    // Whether some exit finds `binding` moved, released or in part so
    [[nodiscard]] auto released_somewhere(usize binding) const -> bool {
        return std::ranges::any_of(left_, [&](const auto& left) {
            const auto& held{left.second[binding]};
            return held.is != status::DEFINED || !held.settled.empty();
        });
    }

    // A write to a field defines it, and the binding once every field is
    auto write_field(const field_place& place, bindings& state) -> void {
        auto& held{state[place.binding]};
        if (held.is == status::DEFINED || held.moved || layout_of(place.binding).empty()) {
            return;
        }

        // An array written at a runtime index is tracked whole, which no element write defines
        if (std::ranges::any_of(place.path, &path_step::runtime_index)) { return; }
        held.written.merge(leaves_at(place.binding, place.path, false));
        if (held.written.contains(all_leaves(place.binding))) {
            held = {.settled = std::move(held.settled)};
        }
    }

    // Reports what `with` writes over that had to be released first
    auto check_replaced(inst_id inst) -> void {
        if (evaluated_ || a_.comp_.ctx().must_release_types.empty()) { return; }
        auto       rec{a_.record(inst)};
        const auto base{as_inst(*rec.ref_field())};
        const auto type{base ? a_.type_owned(inst_ref(*base)) : stdx::none};
        const auto st{type ? type->get_data().as_opt<types::struct_t>() : stdx::none};
        if (!st) { return; }
        const auto moved{settled_as_moved_.find(*base)};
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto name{rec.str_field()};
            rec.skip_ref();
            const auto index{index_of(st->field_names, name)};
            if (!index || !st->fields[*index] || !must_release(*st->fields[*index])) { continue; }
            if (moved != settled_as_moved_.end()) {
                const auto& [binding, settled]{moved->second};
                if (settled.contains(owed_leaves(binding, {path_step{.field = name}}))) {
                    continue;
                }
            }
            if (!reported_.insert(inst).second) { return; }
            drops{a_}.report_unreleased(*st->fields[*index],
                                        {.made = mod_.src_of(inst), .is_overwritten = true});
        }
    }

    // An array is dropped whole or not at all, so an item in one that isn't filled has no owner
    auto note_partly(inst_id store, const field_place& place, bindings& state) -> void {
        auto&      held{state[place.binding]};
        const bool item{std::ranges::any_of(
            place.path, [](const path_step& step) { return step.index || step.runtime_index(); })};
        if (held.is == status::DEFINED || held.moved || !item) { return; }
        if (holds_drop(mod_.data_of(store).bin.lhs)) { held.partly = store; }
    }

    // Reports the items an exit leaves in an array of `binding` that nothing drops
    auto check_partly(usize binding, const binding_state& held) -> void {
        if (!held.partly || held.moved || !reported_.insert(*held.partly).second) { return; }
        DISCARD(a_.comp_.report(
            a_.u_,
            mod_.src_of(*held.partly),
            sema::error::UNDROPPABLE_FIELD,
            fmt::format("Nothing would drop this item where '{}' goes, as not all of its items are "
                        "known to be written by then; collect them in a `std.ArrayList`, or give "
                        "the array every item at once",
                        name_of(binding))));
    }

    // A borrow of a field, which a writable one defines unless the field was moved out
    auto lend_field(const field_place& place, inst_id at, bool writable, bindings& state) -> void {
        if (writable) { owe(place, state); }
        if (state[place.binding].holed) { return read_field(place, at, state); }
        if (writable) { write_field(place, state); }
    }

    [[nodiscard]] static auto spelled(const field_path& path) -> std::string {
        std::string out;
        for (const auto& step : path) {
            if (step.index) {
                out += fmt::format("[{}]", *step.index);
            } else if (step.runtime_index()) {
                out += "[_]";
            } else {
                out += fmt::format(".{}", step.field);
            }
        }
        return out;
    }

    // The path to leaf `leaf` of a binding, as `.a.b` or `[2].x`
    [[nodiscard]] auto leaf_name(usize binding, usize leaf) -> std::string {
        const auto& parts{layout_of(binding)};
        std::string out;
        usize       part{0};
        usize       first{0};
        while (!parts[part].fields.empty() || parts[part].element) {
            const auto& at{parts[part]};
            if (at.element) {
                const auto each{std::max<usize>(parts[*at.element].size, 1)};
                const auto index{(leaf - first) / each};
                out += fmt::format("[{}]", index);
                first += index * each;
                part = *at.element;
                continue;
            }
            const auto field{std::ranges::find_if(at.fields, [&](const auto& f) {
                return leaf - first >= f.offset && leaf - first < f.offset + parts[f.part].size;
            })};
            out += fmt::format(".{}", field->name);
            first += field->offset;
            part = field->part;
        }
        return out;
    }

    // The parts of a binding in `within` that some path here leaves unwritten, as `.a`, `[2]`
    [[nodiscard]] auto missing_fields(usize                          binding,
                                      const field_set&               written,
                                      const stdx::option<field_set>& within = stdx::none)
        -> std::string {
        constexpr usize SHOWN{3};
        const auto missing{field_set::without(within ? *within : all_leaves(binding), written)};
        std::vector<std::string> names;
        for (const auto& r : missing.ranges()) {
            for (auto leaf{r.lo}; leaf < r.hi && names.size() < SHOWN; ++leaf) {
                names.emplace_back(fmt::format("`{}`", leaf_name(binding, leaf)));
            }
        }
        const auto more{missing.size() - names.size()};
        auto       out{fmt::format("{}", fmt::join(names, ", "))};
        if (more != 0) { out += fmt::format(" and {} more", more); }
        return out;
    }

    // A by-value read of a field needs that field written on every path to it
    auto read_field(const field_place& place, inst_id at, bindings& state) -> void {
        const auto held{state[place.binding]};
        if (held.is == status::DEFINED || held.moved) { return; }
        // Taking a value apart reads each part of its hidden local once
        if (held.holed && is_hidden(name_of(place.binding))) { return; }
        // Only a struct's own fields are tracked, not an array's `len` or a method
        const auto needed{leaves_at(place.binding, place.path, true)};
        if (needed.empty() || held.written.contains(needed)) { return; }
        if (held.holed && moved_under_defer(place.binding, at, held)) { return; }
        if (!reported_.insert(at).second) { return; }

        const auto name{fmt::format("{}{}", name_of(place.binding), spelled(place.path))};
        const bool at_runtime{std::ranges::any_of(place.path, &path_step::runtime_index)};
        const auto message{
            at_runtime ? fmt::format("'{}' reads an element at a runtime index, but not every path "
                                     "to it writes {}",
                                     name,
                                     missing_fields(place.binding, held.written, needed))
            : held.holed ? fmt::format("'{}' is used here after {} was moved out",
                                       name,
                                       missing_fields(place.binding, held.written, needed))
            : held.is == status::UNDEFINED
                ? fmt::format("'{}' is read here, but it holds no value yet", name)
                : fmt::format("'{}' is read here, but some paths to this read leave it without a "
                              "value",
                              name)};
        DISCARD(a_.comp_.report(a_.u_,
                                mod_.src_of(at),
                                sema::error::READ_OF_UNDEFINED,
                                message,
                                undefined_note(place.binding, held)));
    }

    [[nodiscard]] auto undefined_note(usize binding, const binding_state& held) const
        -> diagnostic_note {
        const auto name{name_of(binding)};
        if (held.holed) {
            return a_.comp_.located_note(a_.u_,
                                         mod_.src_of(*held.cause),
                                         fmt::format("a field of '{}' is moved out here", name));
        }
        const bool at_declaration{
            mod_.tag_of(*held.cause) == tag::let_value ||
            same_node(mod_.src_of(*held.cause), mod_.src_of(order_[binding]))};
        const auto note{fmt::format(
            "'{}' is {} `undefined` here", name, at_declaration ? "declared" : "set to")};
        return a_.comp_.located_note(a_.u_, mod_.src_of(*held.cause), note);
    }

    auto read(usize binding, inst_id at, bindings& state) -> void {
        const auto held{state[binding]};
        if (held.is == status::DEFINED) { return; }
        if (held.moved) { return use_after_move(binding, at, state); }
        state[binding] = {};
        if (held.holed && moved_under_defer(binding, at, held)) { return; }
        if (!reported_.insert(at).second) { return; }

        DISCARD(a_.comp_.report(a_.u_,
                                mod_.src_of(at),
                                sema::error::READ_OF_UNDEFINED,
                                whole_read_message(binding, held),
                                undefined_note(binding, held)));
    }

    // Names the fields still missing when some of a binding's fields were written
    [[nodiscard]] auto whole_read_message(usize binding, const binding_state& held) -> std::string {
        const auto name{name_of(binding)};
        const bool every_path{held.is == status::UNDEFINED};
        if (held.holed) {
            return fmt::format("'{}' is used whole here after {} was moved out of it",
                               name,
                               missing_fields(binding, held.written));
        }
        if (held.written.empty()) {
            return every_path ? fmt::format("'{}' is read here, but it holds no value yet", name)
                              : fmt::format("'{}' is read here, but some paths to this read "
                                            "leave it without a value",
                                            name);
        }
        return fmt::format("'{}' is read here, but not every path to it writes {}",
                           name,
                           missing_fields(binding, held.written));
    }

    // A mutable borrow may write the whole binding, which nothing here can see
    static auto fill(usize binding, bindings& state) -> void { state[binding] = {}; }

    [[nodiscard]] auto capture(inst_id inst, bindings state) const -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto binding{tracked(*rec.ref_field())};
            const auto how{rec.u32_field()};
            rec.skip_str();
            const bool writable{(how & flags::CAPTURE_BY_REF) != 0 &&
                                (how & flags::CAPTURE_SHARED) == 0};
            if (binding && writable) { fill(*binding, state); }
        }
        return state;
    }

    // Whether the receiver of `call` was copied before its arguments ran
    [[nodiscard]] auto reads_first(inst_id call) const -> bool {
        return a_.early_receivers_.contains(call) && takes_by_value(call);
    }

    [[nodiscard]] auto call_method(inst_id inst, bindings state) -> flow_state {
        using enum ast::type_modifier::modifier;
        auto       rec{a_.record(inst)};
        const auto receiver{*rec.ref_field()};
        const auto binding{tracked(receiver)};
        const auto how{a_.receiver_uses_.find(inst)};
        if (how == a_.receiver_uses_.end()) { return state; }
        if (how->second == VALUE && lends_move_only(receiver)) {
            hand_on(inst, receiver, state);
            return state;
        }
        if (!binding) { return call_field_method(inst, receiver, how->second, std::move(state)); }
        switch (how->second) {
        case VALUE:    read(*binding, inst, state); break;
        case MUT_REF:
        case MUT_PTR:
        case POLY_REF:
        case POLY_PTR: fill(*binding, state); break;
        default:       break;
        }
        return state;
    }

    // A method called on a field reads that field, or writes it through `&mut self`
    [[nodiscard]] auto
    call_field_method(inst_id inst, ref receiver, ast::type_modifier::modifier how, bindings state)
        -> flow_state {
        using enum ast::type_modifier::modifier;
        const auto place{field_place_of(receiver)};
        if (!place) { return state; }
        switch (how) {
        case VALUE:    read_field(*place, inst, state); break;
        case MUT_REF:
        case MUT_PTR:
        case POLY_REF:
        case POLY_PTR: lend_field(*place, inst, true, state); break;
        default:       lend_field(*place, inst, false, state); break;
        }
        return state;
    }

    // Whether `r` is move-only or reaches a move-only value that calling a method would copy
    [[nodiscard]] auto lends_move_only(ref r) -> bool {
        const auto type{a_.type_owned(r)};
        const auto pointee{type ? types::pointee_of(*type) : stdx::none};
        return type && move_only_type(pointee ? *pointee : *type);
    }

    // `x.await`, or a method that takes `self` by value, takes `taken` from the local that owns it
    auto hand_on(inst_id at, ref taken, bindings& state) -> void {
        const auto inst{as_inst(taken)};
        if (!inst) { return; }
        const auto t{mod_.tag_of(*inst)};
        const auto type{a_.type_owned(taken)};
        if (const auto pointee{types::pointee_of(*type)}) { return copy_of(at, ref{}, *pointee); }
        if (names_value(taken) || t == tag::alloc_mut) {
            if (is_hidden(a_.record(*inst).str_field())) { return; }
            return take_out(at, taken, state);
        }

        const bool part{t == tag::field_ptr || t == tag::field_val};
        if (t == tag::capture) { return copy_of(at, taken, *type); }
        const bool stays{t == tag::elem_ptr || t == tag::elem_val || t == tag::deref};
        if (stays || (part && a_.part_move_bar(taken))) { return copy_of(at, ref{}, *type); }
        const auto root{part ? root_of(taken) : stdx::none};
        if (root && mod_.tag_of(*root) == tag::capture) {
            return copy_of(at, inst_ref(*root), *type);
        }
        if (part && root && tracked(inst_ref(*root))) { take_out(at, taken, state); }
    }

    // Leaves the local `taken` undefined, or the field of one that it is
    auto take_out(inst_id at, ref taken, bindings& state) -> void {
        if (const auto binding{tracked(taken)}) {
            if (state[*binding].is != status::DEFINED) { read(*binding, at, state); }
            state[*binding] = {.is = status::UNDEFINED, .cause = at, .moved = true};
            return;
        }
        const auto place{field_place_of(taken)};
        if (!place || state[place->binding].moved) { return; }
        read_field(*place, at, state);
        empty_field(*place, at, state);
    }

    // Leaves the field at `place` without a value
    auto empty_field(const field_place& place, inst_id at, bindings& state) -> void {
        auto& held{state[place.binding]};
        if (held.moved) { return; }
        const auto leaves{leaves_at(place.binding, place.path, false)};
        if (held.is == status::DEFINED) { held.written = all_leaves(place.binding); }
        held.written = field_set::without(held.written, leaves);
        held.settled.merge(leaves);
        held.is    = status::UNDEFINED;
        held.cause = at;
        held.holed = true;
    }

    static auto leave(pending& jumps, inst_id target, bindings state) -> void {
        auto& arrived{jumps[target]};
        arrived = join(std::move(arrived), flow_state{std::move(state)});
    }

    [[nodiscard]] static auto take(pending& jumps, inst_id target) -> flow_state {
        const auto it{jumps.find(target)};
        if (it == jumps.end()) { return stdx::none; }
        auto arrived{std::move(it->second)};
        jumps.erase(it);
        return arrived;
    }

    // Whether a loop's condition is known to hold, so only a `break` leaves it
    [[nodiscard]] auto never_exits(gsl::span<const inst_id> cond) const -> bool {
        if (cond.empty() || mod_.tag_of(cond.back()) != tag::yield) { return false; }
        return known_condition(mod_.data_of(cond.back()).un.operand) == true;
    }

    [[nodiscard]] auto loop(inst_id inst, bindings entry) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_str();
        const auto loop_flags{rec.u32_field()};
        const auto cond{rec.body_field()};
        const auto body{rec.body_field()};
        const auto cont{rec.body_field()};
        const auto else_body{rec.body_field()};
        const bool has_cond{(loop_flags & flags::HAS_COND) != 0};
        const bool do_while{(loop_flags & flags::DO_WHILE) != 0};

        const flow_state in{std::move(entry)};
        flow_state       head{in};
        flow_state       tested;
        // Each binding's state at the head changes at most twice before it settles
        for (usize round{0}; round < (2 * tracked_.size()) + 2; ++round) {
            auto state{head};
            if (has_cond && !do_while) { tested = state = walk(cond, std::move(state)); }
            state = walk(body, std::move(state));
            state = walk(cont, join(std::move(state), take(repeats_, inst)));
            if (has_cond && do_while) { tested = state = walk(cond, std::move(state)); }

            auto next{join(in, state)};
            if (same(next, head)) { break; }
            head = std::move(next);
        }

        const bool exits{has_cond && !never_exits(cond)};
        auto       out{exits ? walk(else_body, tested) : flow_state{}};
        return join(std::move(out), take(breaks_, inst));
    }

    [[nodiscard]] auto for_loop(inst_id inst, bindings entry) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_str();
        const bool unrolled{(rec.u32_field() & flags::UNROLL) != 0};
        const auto iterables{rec.refs_field()};
        const auto body{rec.body_field()};
        const auto else_body{rec.body_field()};

        unrolling_ += unrolled ? 1 : 0;
        const auto done{gsl::finally([&] { unrolling_ -= unrolled ? 1 : 0; })};
        has_unrolled_ = has_unrolled_ || unrolled;

        const flow_state in{std::move(entry)};
        flow_state       head{in};
        flow_state       last;
        for (usize round{0}; round < (2 * tracked_.size()) + 2; ++round) {
            last = join(walk(body, head), take(repeats_, inst));
            auto next{join(in, last)};
            if (same(next, head)) { break; }
            head = std::move(next);
        }

        // An unrolled body is written out for each item, so what it writes is written after it
        if (unrolled) { head = std::move(last); }

        // A loop that runs to its end has given away every item of an array it takes them from
        for (const auto walked : iterables) {
            const auto made{as_inst(walked)};
            if (!head || !made || !a_.given_items_.contains(*made)) { continue; }
            if (const auto binding{tracked(walked)}) { settle(*binding, {}, *head); }
        }

        // A loop that runs to its end has written every element of an array it fills
        if (const auto filled{filled_by(inst)}; filled && head) { write_part(*filled, *head); }
        return join(walk(else_body, head), take(breaks_, inst));
    }

    // The array a `for` over exactly `0..len` fills, writing `a[i]` before anything else each pass
    [[nodiscard]] auto filled_by(inst_id loop) const -> stdx::option<field_place> {
        auto rec{a_.record(loop)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        const auto body{rec.body_field()};
        if (breaks_out_of(body, loop)) { return stdx::none; }

        std::vector<std::pair<ref, u32>> counters;
        for (const auto inst : body) {
            const auto t{mod_.tag_of(inst)};
            if (t == tag::bind) {
                auto bound{a_.record(inst)};
                bound.skip_str();
                counters.emplace_back(inst_ref(inst), bound.u32_field());
                continue;
            }
            if (t == tag::store) {
                if (auto place{element_filled(inst, iterables, counters)}) { return place; }
            }
            // Anything that may jump or branch can skip the write
            bool nested{false};
            each_operand(inst, [](ref) {}, [&](gsl::span<const inst_id>) { nested = true; });
            if (nested || t == tag::repeat || t == tag::break_to || t == tag::ret ||
                t == tag::ret_value) {
                return stdx::none;
            }
        }
        return stdx::none;
    }

    // How many items walking `walked` gives, or whether nothing bounds it, none when unknown
    struct walk_length {
        usize items{0};
        bool  is_open{false};
    };
    [[nodiscard]] auto length_of(ref walked) const -> stdx::option<walk_length> {
        const auto made{as_inst(walked)};
        if (made && mod_.tag_of(*made) == tag::range) {
            auto       bounds{a_.record(*made)};
            const auto lo{bounds.ref_field()};
            const auto hi{bounds.ref_field()};
            const auto first{lo ? constant_index(*lo) : usize{0}};
            if (!hi) { return walk_length{.is_open = true}; }
            const auto end{constant_index(*hi)};
            if (!first || !end) { return stdx::none; }
            const bool inclusive{(bounds.u32_field() & flags::INCLUSIVE) != 0};
            return walk_length{.items = std::max(*first, *end) - std::min(*first, *end) +
                                        (inclusive ? 1 : 0)};
        }
        if (made && mod_.tag_of(*made) == tag::str) {
            return walk_length{.items = mod_.string(mod_.data_of(*made).str).size()};
        }
        const auto held{made ? a_.values_.find(*made) : a_.values_.end()};
        const auto global{held == a_.values_.end() ? stdx::none
                                                   : held->second.as_opt<global_const>()};
        const auto type{global ? stdx::option<const types::type&>{*global->type}
                               : a_.type_owned(walked)};
        const auto pointee{type ? types::pointee_of(*type) : stdx::none};
        const auto walks{pointee ? pointee : type};
        const auto arr{walks ? walks->get_data().as_opt<types::array>() : stdx::none};
        const auto len{arr ? arr->len.known() : stdx::none};
        return len ? stdx::option<walk_length>{walk_length{.items = *len}} : stdx::none;
    }

    // Whether walking `iterables` together, which ends with the shortest, takes `len` turns
    [[nodiscard]] auto
    takes_turns(gsl::span<const ref> iterables, usize len, const types::type& item) const -> bool {
        bool bounded{false};
        bool unsure{false};
        for (const auto walked : iterables) {
            const auto length{length_of(walked)};
            if (!length) {
                unsure = true;
            } else if (!length->is_open) {
                if (length->items < len) { return false; }
                bounded = true;
            }
        }
        // A slice may be shorter, which would drop items that were never written
        if (unsure && (holds_drop_type(item) || must_release(item))) { return false; }
        return bounded || unsure;
    }

    [[nodiscard]] auto holds_drop_type(const types::type& type) const -> bool {
        return types::needs_drop(a_.comp_.ctx().drop_types, type);
    }

    // The array `store` writes at a counter of a range over its whole length
    [[nodiscard]] auto element_filled(inst_id                              store,
                                      gsl::span<const ref>                 iterables,
                                      gsl::span<const std::pair<ref, u32>> counters) const
        -> stdx::option<field_place> {
        const auto element{as_inst(mod_.data_of(store).bin.lhs)};
        if (!element || mod_.tag_of(*element) != tag::elem_ptr) { return stdx::none; }
        auto       rec{a_.record(*element)};
        const auto array{*rec.ref_field()};
        const auto index{*rec.ref_field()};
        const auto counter{std::ranges::find(counters, index, &std::pair<ref, u32>::first)};
        if (counter == counters.end() || counter->second >= iterables.size()) { return stdx::none; }

        // The counter's range runs `0..len` forward, one element at a time
        const auto range{as_inst(iterables[counter->second])};
        if (!range || mod_.tag_of(*range) != tag::range) { return stdx::none; }
        auto       bounds{a_.record(*range)};
        const auto lo{bounds.ref_field()};
        const auto hi{bounds.ref_field()};
        const auto arr{a_.type_owned(array)};
        const auto shape{arr ? elements_of(*arr) : stdx::none};
        const bool inclusive{(bounds.u32_field() & flags::INCLUSIVE) != 0};
        // Compile time knows no types or values on a path it didn't take, so none there falls short
        const bool unseen{evaluated_ && !arr};
        const auto first{lo ? constant_index(*lo) : usize{0}};
        const bool from_zero{first ? *first == 0 : unseen};
        if (inclusive || !from_zero ||
            (!unseen && (!shape || !shape->len || (hi && constant_index(*hi) != shape->len) ||
                         !takes_turns(iterables, *shape->len, *shape->type)))) {
            return stdx::none;
        }

        if (const auto binding{tracked(array)}) {
            return field_place{.binding = *binding, .path = {}};
        }
        auto place{field_place_of(array)};
        if (!place || std::ranges::any_of(place->path, &path_step::runtime_index)) {
            return stdx::none;
        }
        return place;
    }

    // Whether a `break` anywhere in `body` leaves `loop`
    [[nodiscard]] auto breaks_out_of(gsl::span<const inst_id> body, inst_id loop) const -> bool {
        for (const auto inst : body) {
            const auto& d{mod_.data_of(inst)};
            if (mod_.tag_of(inst) == tag::break_to && as_inst(d.bin.lhs) == loop) { return true; }
            bool found{false};
            each_operand(
                inst,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) {
                    found = found || breaks_out_of(nested, loop);
                });
            if (found) { return true; }
        }
        return false;
    }

    // A write of a whole binding or of one of its parts
    auto write_part(const field_place& place, bindings& state) -> void {
        if (!place.path.empty()) { return write_field(place, state); }
        if (!state[place.binding].moved) { fill(place.binding, state); }
    }

    // Marks each binding `pattern` makes, at any depth, as holding a value
    auto bind_anew(gsl::span<const inst_id> pattern, bindings& state) -> void {
        for (const auto inst : pattern) {
            if (const auto binding{tracked(inst_ref(inst))}) {
                state[*binding] = {};
                for (auto& flag : flags_) {
                    if (flag.binding == *binding) { flag.changes.insert_or_assign(inst, true); }
                }
            }
            each_operand(
                inst,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) { bind_anew(nested, state); });
        }
    }

    [[nodiscard]] auto match(inst_id inst, bindings state) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_ref().skip_u32();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_str(); }
        rec.skip_index();

        const auto arms{rec.count()};
        if (arms == 0) { return state; }
        flow_state out;
        for (u32 i{0}; i < arms; ++i) {
            rec.skip_refs();
            const auto copied{[&](inst_id bound) {
                const auto name{a_.record(bound).str_field()};
                return std::ranges::any_of(a_.copied_captures_, [&](const auto& c) {
                    return c.construct == inst && c.arm == i && c.name == name;
                });
            }};
            const auto pattern{rec.body_field()};
            check_captured_copies(pattern, copied);
            // What an arm captures is new each time the arm is taken, as in a loop's next turn
            auto taken{state};
            bind_anew(pattern, taken);
            auto guarded{walk(rec.body_field(), std::move(taken))};
            out = join(std::move(out), walk(rec.body_field(), std::move(guarded)));
        }
        return out;
    }

    // The fix that has the capture `bound` borrow what it now copies, `|x|` becoming `|&x|`
    [[nodiscard]] auto capture_by_reference(inst_id bound) const -> std::vector<diagnostic_fix> {
        const auto& u{a_.u_};
        const auto  span{a_.comp_.span_of(u, mod_.src_of(bound))};
        const auto  name{a_.record(bound).str_field()};
        if (u.source->source_between(span.start, span.end) != name) { return {}; }
        // `|mut x|` asks for a value of its own to change
        const source_location before{span.start.line, span.start.column - (span.start.column > 0)};
        const auto            lead{u.source->source_between(before, span.start)};
        if (lead != "|" && lead != " ") { return {}; }
        const source_location far{span.start.line,
                                  span.start.column - std::min<usize>(span.start.column, 4)};
        if (u.source->source_between(far, span.start) == "mut ") { return {}; }
        return {{.title = fmt::format("Capture '{0}' by reference with '&{0}'", name),
                 .edits = {fix_edit{.span = {span.start, span.start}, .replacement = "&"}}}};
    }

    // Reports each move-only value the names at the front of `body` copy, as `copied` tells
    template <typename Copied>
    auto check_captured_copies(gsl::span<const inst_id> body, const Copied& copied) -> void {
        for (const auto bound : body) {
            if (mod_.tag_of(bound) != tag::bind) { continue; }
            auto rec{a_.record(bound)};
            rec.skip_str().skip_u32();
            const auto by{static_cast<ast::type_modifier::modifier>(rec.u32_field())};
            if (by == ast::type_modifier::modifier::VALUE && copied(bound) &&
                move_only(inst_ref(bound))) {
                copy(bound, ref{}, inst_ref(bound), capture_by_reference(bound));
            }
        }
    }

    // Whether the value `r` has something to drop
    [[nodiscard]] auto holds_drop(ref r) const -> bool {
        const auto type{a_.type_owned(r)};
        return type && types::needs_drop(a_.comp_.ctx().drop_types, *type);
    }

    // The prelude hands values on without writing `move`, for the rest of the program to call
    [[nodiscard]] auto hands_on_unmarked(ref r) const -> bool {
        return a_.comp_.is_prelude_source(a_.u_) && holds_drop(r);
    }

    // The state the body starts in, where no temporary has been made yet
    [[nodiscard]] auto at_entry() const -> bindings {
        bindings state(tracked_.size());
        for (const auto temp : a_.temps_) {
            state[tracked_.at(temp)] = {.is = status::UNDEFINED, .cause = temp, .moved = true};
        }
        return state;
    }

    // Whether the exit that drops `inst`'s locals takes `value` with it, which is in one of them
    [[nodiscard]] auto carries_own(inst_id inst, ref value) const -> bool {
        auto       rec{a_.record(inst)};
        const auto carried{rec.ref_field()};
        if (!carried || *carried != value) { return false; }
        const auto from{as_inst(value)};
        const bool loads{from && mod_.tag_of(*from) == tag::load};
        const auto root{root_of(loads ? mod_.data_of(*from).un.operand : value)};
        return root && std::ranges::contains(rec.refs_field(), inst_ref(*root));
    }

    // Hands on what the exit takes with it, and keeps what its locals hold there
    auto leave_drops(inst_id inst, bindings& state) -> void {
        settle_part(inst, state);
        auto       rec{a_.record(inst)};
        const auto carried{rec.ref_field()};
        if (carried && names_value(*carried) && carries_own(inst, *carried)) {
            if (const auto binding{tracked(*carried)}) {
                if (state[*binding].is != status::DEFINED) { read(*binding, inst, state); }
                state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                handed_on_      = *carried;
            }
        }
        left_.insert_or_assign(inst, state);
    }

    // Marks the hidden local a destructuring takes `part` out of, whether it does
    auto take_apart(inst_id part, bindings& state) const -> bool {
        const drops apart{a_};
        const auto  root{apart.root_of(inst_ref(part))};
        if (!root || !holds_drop(inst_ref(part)) || !apart.is_taken_apart(*root)) { return false; }
        if (const auto binding{tracked(inst_ref(*root))}) {
            state[*binding].is    = status::UNDEFINED;
            state[*binding].cause = part;
            state[*binding].holed = true;
        }
        return true;
    }

    // Takes the part `part` of the local `root` out, unless the local's own drop needs it whole
    auto leave_with_part(inst_id part, ref root, bindings& state) -> void {
        for (auto at{stdx::option<inst_id>{part}}; at && inst_ref(*at) != root;) {
            const auto t{mod_.tag_of(*at)};
            if (t != tag::field_val && t != tag::field_ptr) {
                return copy(part, ref{}, inst_ref(part));
            }
            const auto object{*a_.record(*at).ref_field()};
            const auto type{a_.type_owned(object)};
            if (type && marked_.contains(type.raw())) {
                if (!reported_.insert(part).second) { return; }
                DISCARD(a_.comp_.report(
                    a_.u_,
                    mod_.src_of(part),
                    sema::error::ILLEGAL_MOVE,
                    fmt::format("This takes a field out of a '{}', which is released whole; take "
                                "it with `std.mem.replace`, which leaves a value in its place",
                                a_.comp_.ctx().type_display_name(*type))));
                return;
            }
            at = as_inst(object);
        }
        take_out(part, inst_ref(part), state);
    }

    // What the paths that arrive with `held` leave of the part at `path`
    [[nodiscard]] auto verdict_of(usize binding, const binding_state& held, const field_path& path)
        -> verdict {
        if (held.is == status::DEFINED) { return verdict::ALWAYS; }
        const auto unknown{held.is == status::UNDEFINED ? verdict::NEVER : verdict::FLAG};
        if (held.moved) { return unknown; }
        const auto needed{leaves_at(binding, path, false)};
        if (!needed.empty() && held.written.contains(needed)) { return verdict::ALWAYS; }
        return held.is == status::UNDEFINED && field_set::both(held.written, needed).empty()
                   ? verdict::NEVER
                   : verdict::FLAG;
    }

    // A payload written while its union may hold another variant, whose own is lost
    auto report_payload(const analyzer::drop_site& site) -> void {
        if (!reported_.insert(site.at).second) { return; }
        DISCARD(a_.comp_.report(
            a_.u_,
            mod_.src_of(site.at),
            sema::error::PAYLOAD_OVERWRITTEN,
            "This writes one variant's payload over whatever the union holds, which has something "
            "to drop; assign the whole union, as `u = .{ .name = value }`"));
    }

    // Hands on each temporary `inst` takes, through a literal that only now gets its type
    auto take_temps(inst_id inst, bindings& state) -> void {
        if (a_.temps_.empty()) { return; }
        const drops      temps{a_};
        std::vector<ref> given;
        each_operand(
            inst,
            [&](ref r) {
                if (temps.takes(inst, r)) { given.emplace_back(r); }
            },
            [](auto) {});
        // `.make()?` takes what the call made before it knows its type, as its failure leaves then
        const bool waits{temps.passes_on(inst) && mod_.tag_of(inst) != tag::unwrap};
        if (given.empty() || waits) { return; }
        take_parts(inst, given, state);
    }

    // Takes each temporary that `given` hands to `inst`, or the field of one
    auto take_parts(inst_id inst, gsl::span<const ref> given, bindings& state) -> void {
        for (const auto part : drops{a_}.parts_of(given)) {
            // Taken already, as the exit dropped the rest
            if (exiting_.contains(part)) { continue; }
            if (const auto binding{a_.temps_.contains(part) ? tracked(inst_ref(part))
                                                            : stdx::none}) {
                state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                continue;
            }
            // `make().a` takes one field of what the call made
            const auto t{mod_.tag_of(part)};
            if ((t != tag::field_val && t != tag::field_ptr) || !holds_drop(inst_ref(part))) {
                continue;
            }
            const auto root{root_of(inst_ref(part))};
            if (root && a_.temps_.contains(*root)) {
                leave_with_part(part, inst_ref(*root), state);
            }
        }
    }

    // `_ = x` drops `x` there and then
    auto drop_discarded(inst_id inst, bindings& state) -> void {
        auto named{mod_.data_of(inst).un.operand};
        if (!holds_drop(named)) { return; }
        if (const auto read{as_inst(named)}; read && mod_.tag_of(*read) == tag::load) {
            named = mod_.data_of(*read).un.operand;
        }
        if (const auto binding{tracked(named)};
            binding && (names_value(named) || tracks_alloc(named))) {
            state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
        }
    }

    // Settles each drop's branch by what its local holds there, with a flag where paths differ
    auto settle_drops(gsl::span<const inst_id> body) -> void {
        std::vector<std::pair<usize, usize>> asked; // a site, and the flag it asks
        const auto                           judged{left_};
        if (has_unrolled_) {
            // Every arm some turn took is walked, as each turn's code is there to drop for
            const auto before{a_.comp_.speculate()};
            const auto reported{reported_};
            every_turn_ = true;
            DISCARD(walk(body, at_entry()));
            a_.comp_.abandon(before);
            reported_ = reported;
        }
        // What the exits past each local do with it
        ankerl::unordered_dense::map<inst_id, std::pair<inst_id, verdict>> ends;
        for (usize i{0}; i < a_.drop_sites_.size(); ++i) {
            auto&      site{a_.drop_sites_[i]};
            auto       binding{tracked(inst_ref(site.local))};
            const auto left{left_.find(site.at)};
            field_path path;
            if (site.written) {
                const auto place{field_place_of(*site.written)};
                binding = place ? stdx::option<usize>{place->binding} : tracked(*site.written);
                if (place) { path = place->path; }
            }
            for (const auto name : site.path) { path.emplace_back<path_step>({.field = name}); }
            // An exit nothing reaches drops nothing
            const bool apart{binding && left != left_.end() &&
                             left->second[*binding].is != status::DEFINED};
            const auto how{left == left_.end() ? verdict::NEVER
                           : site.when != analyzer::drop_site::state::ANY
                               ? (apart == (site.when == analyzer::drop_site::state::APART)
                                      ? verdict::ALWAYS
                                      : verdict::NEVER)
                           : binding ? verdict_of(*binding, left->second[*binding], path)
                                     : verdict::ALWAYS};
            if (how == verdict::NEVER) {
                a_.undropped_[site_key(site)].emplace_back(
                    site.when == analyzer::drop_site::state::ANY ? site.path
                                                                 : analyzer::part_path{});
            } else {
                const auto last{judged.find(site.at)};
                check_released(site,
                               binding,
                               path,
                               binding && last != judged.end() ? last->second[*binding]
                                                               : binding_state{});
            }
            if (!site.written && mod_.tag_of(site.at) == tag::drops) {
                auto& [at, end]{ends.try_emplace(site.local, site.at, how).first->second};
                // Exits that differ, or the parts of one split up, drop it only sometimes
                end = end == how ? how : verdict::FLAG;
                at  = site.at;
            }
            if (!site.written && binding && left != left_.end() && how != verdict::ALWAYS) {
                check_partly(*binding, left->second[*binding]);
            }
            if (site.is_payload && how != verdict::NEVER) { report_payload(site); }
            if (how != verdict::FLAG) {
                go_to(*site.branch, how == verdict::ALWAYS);
                continue;
            }
            const auto known{std::ranges::find_if(
                flags_, [&](const flagged& f) { return f.binding == *binding && f.path == path; })};
            asked.emplace_back(i, static_cast<usize>(known - flags_.begin()));
            if (known == flags_.end()) {
                flags_.emplace_back<flagged>(
                    {.binding = *binding,
                     .path    = std::move(path),
                     .slot    = make_flag(!a_.temps_.contains(order_[*binding]))});
            }
        }
        for (const auto& [local, end] : ends) {
            const auto t{mod_.tag_of(local)};
            const auto node{a_.src_of(local).as_opt<ast::node_id>()};
            const bool declared{t == tag::let_value || t == tag::alloc_mut || t == tag::param ||
                                t == tag::bind};
            if (!node || !declared || is_hidden(a_.record(local).str_field()) ||
                end.second == verdict::NEVER) {
                continue;
            }
            a_.u_.source->index.note_dropped(node->get_index(), end.second == verdict::FLAG);
        }
        if (flags_.empty()) { return; }

        // Walked again to see where each flagged value comes and goes
        const auto before{a_.comp_.speculate()};
        DISCARD(walk(body, at_entry()));
        a_.comp_.abandon(before);
        for (const auto& flag : flags_) {
            for (const auto& [inst, holds] : flag.changes) { write_flag(flag, inst, holds); }
        }
        for (const auto& [site, flag] : asked) { ask_flag(a_.drop_sites_[site], flags_[flag]); }
    }

    [[nodiscard]] static auto site_key(const analyzer::drop_site& site) -> u64 {
        return (u64{std::to_underlying(site.at)} << 32U) | std::to_underlying(site.local);
    }

    static auto go_to(gir::instruction& branch, bool dropping) -> void {
        branch.kind           = gir::instruction_kind::GOTO;
        branch.target_segment = dropping ? branch.true_segment : branch.false_segment;
        branch.operands       = {};
        branch.true_segment.reset();
        branch.false_segment.reset();
    }

    // Notes which flagged values `inst` gave or took
    auto note_changes(inst_id inst, const bindings& before, const bindings& after) -> void {
        for (auto& flag : flags_) {
            const auto was{verdict_of(flag.binding, before[flag.binding], flag.path)};
            const auto is{verdict_of(flag.binding, after[flag.binding], flag.path)};
            if (was != is && is != verdict::FLAG) {
                flag.changes.insert_or_assign(inst, is == verdict::ALWAYS);
            }
        }
    }

    [[nodiscard]] auto flag_value(bool holds) -> gir::value {
        auto& type{a_.builtin(types::type_kind::BOOL)};
        return a_.constant(a_.comp_.constants().intern(holds, type), type);
    }

    // A slot on entry that says whether its value is there, as a local's is once declared
    [[nodiscard]] auto make_flag(bool holds) -> gir::value {
        auto&      type{a_.builtin(types::type_kind::BOOL)};
        auto&      entry{*a_.gir_fn_->get_segment(gir::segment_id{0})};
        const auto slot{a_.gir_fn_->next_local_id(gir::local_kind::ALLOCA)};
        DISCARD(entry.insert_after(stdx::none,
                                   {.kind           = gir::instruction_kind::STORE,
                                    .type           = type,
                                    .result         = slot,
                                    .operands       = {flag_value(holds)},
                                    .is_initializer = true}));
        DISCARD(entry.insert_after(
            stdx::none, {.kind = gir::instruction_kind::ALLOCA, .type = type, .result = slot}));
        return gir::value{slot, type};
    }

    // Writes `holds` to `flag` wherever the code of `inst` ends
    auto write_flag(const flagged& flag, inst_id inst, bool holds) -> void {
        const auto found{a_.emitted_after_.find(inst)};
        if (found == a_.emitted_after_.end()) { return; }
        for (const auto& [segment, last] : found->second) {
            if (last && last->is_terminator()) { continue; }
            DISCARD(segment->insert_after(last,
                                          {.kind     = gir::instruction_kind::STORE,
                                           .type     = flag.slot.type,
                                           .result   = flag.slot.local(),
                                           .operands = {flag_value(holds)}}));
        }
    }

    // Has the branch in front of a drop go by what `flag` says
    auto ask_flag(const analyzer::drop_site& site, const flagged& flag) -> void {
        const auto held{a_.gir_fn_->next_local_id(gir::local_kind::TEMPORARY)};
        DISCARD(site.segment->insert_before(*site.branch,
                                            {.kind     = gir::instruction_kind::LOAD,
                                             .type     = flag.slot.type,
                                             .result   = held,
                                             .operands = {flag.slot}}));
        site.branch->operands.front() = gir::value{held, flag.slot.type};
    }

  private:
    analyzer&       a_;
    const module_t& mod_;
    // The types declared `@[move_only]`, none of which means no copy needs checking
    const types::move_only_set& marked_;
    bool                        evaluated_;
    // Each tracked `let mut` or `let`, and its index in a path's bindings
    ankerl::unordered_dense::map<inst_id, usize> tracked_;
    std::vector<inst_id>                         order_;
    pending                                      breaks_;
    pending                                      repeats_;
    ankerl::unordered_dense::set<inst_id>        reported_;
    // The instructions that build a value some `return` hands on
    ankerl::unordered_dense::set<inst_id> returned_;
    // Whether each type met so far can be copied, and whether any of them can't
    ankerl::unordered_dense::map<const types::type*, bool> copyable_;
    bool                                                   copies_matter_{false};
    // What follows the instruction being stepped in its body
    gsl::span<const inst_id> rest_;
    // How each binding tracked by its parts numbers its leaves, which `written` sets hold
    ankerl::unordered_dense::map<usize, layout> layouts_;
    // The arrays of each binding that a write at a known index reaches, by their path
    ankerl::unordered_dense::map<usize, std::vector<field_path>> indexed_;
    // The arrays of each binding that a write at a runtime index reaches
    ankerl::unordered_dense::map<usize, std::vector<field_path>> runtime_indexed_;
    // A by-value read of a move-only part and the binding it reads, until its use is seen
    stdx::option<std::pair<inst_id, ref>> pending_part_;
    u32                                   comptime_depth_;
    // The `errdefer` copies whose value has been handed on, as the last walk over each found
    ankerl::unordered_dense::set<inst_id> skipped_;
    // The parts of temporaries that an exit took before it dropped the rest
    ankerl::unordered_dense::set<inst_id> exiting_;
    // What ends the innermost body being walked that leaves the function
    stdx::option<inst_id> exit_;
    // What each exit's locals hold as they are dropped, as the last walk over it found
    ankerl::unordered_dense::map<inst_id, bindings> left_;
    std::vector<flagged>                            flags_;
    // What of each local moved by a `move` had nothing left to release then
    ankerl::unordered_dense::map<inst_id, std::pair<usize, field_set>> settled_as_moved_;
    // The locals with an array some of whose items are released on their own
    ankerl::unordered_dense::set<usize> released_items_;
    // How many `unroll`s the walk is in, and whether it covers each of their turns
    u32  unrolling_{0};
    bool has_unrolled_{false};
    bool every_turn_{false};
    // The local an exit takes with it, handed on as the others were dropped
    ref handed_on_{to_ref(well_known::none)};
};

auto analyzer::check_definedness(gsl::span<const inst_id> body, bool evaluated) -> void {
    definedness{*this, evaluated}.run(body);
}

auto analyzer::check_default_moves(gsl::span<const gsl::span<const inst_id>> defaults,
                                   gsl::span<const inst_id>                  params) -> bool {
    return definedness{*this, is_comptime()}.run_defaults(defaults, params);
}

auto analyzer::explain_failed_eval(gsl::span<const inst_id> body, stop why) -> stop {
    if (why != stop::RUNTIME) { return why; }
    const auto reported{comp_.report_count()};
    check_definedness(body, true);
    return comp_.report_count() == reported ? why : stop::POISON;
}

} // namespace ghoti::sema::analysis
