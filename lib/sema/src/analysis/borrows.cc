#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "default_args.hh"
#include "markers.hh"
#include "module/sema/error.hh"
#include "operators.hh"
#include "races.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "started_frames.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

using modifier = ast::type_modifier::modifier;

// The loans a slot may carry, sorted
using loan_set = std::vector<u32>;
// The loans of each of a value's slots
using slot_loans = std::vector<loan_set>;

auto add_loans(loan_set& to, const loan_set& from) -> void {
    if (from.empty()) { return; }
    loan_set both;
    both.reserve(to.size() + from.size());
    std::ranges::set_union(to, from, std::back_inserter(both));
    to = std::move(both);
}

[[nodiscard]] auto all_of(const slot_loans& slots) -> loan_set {
    loan_set out;
    for (const auto& slot : slots) { add_loans(out, slot); }
    return out;
}

// The way from a local to a part of it: field names, `*` through a borrow and `[]` for any element
using place_path = std::vector<std::string_view>;

constexpr std::string_view THROUGH{"*"};
constexpr std::string_view ELEMENT{"[]"};
// The slice that a `view` gives, as a field of what it is a view of
constexpr std::string_view VIEWED{"view()"};

// An element at an index known at compile time is `[3]`
[[nodiscard]] auto is_element(std::string_view step) noexcept -> bool {
    return step.starts_with('[');
}
[[nodiscard]] auto gives_number(syntax::builtin_t which) noexcept -> bool {
    using syntax::builtin_t;
    switch (which) {
    case builtin_t::INT_CAST:
    case builtin_t::TRUNCATE:
    case builtin_t::INT_FROM_BOOL:
    case builtin_t::INT_FROM_FLOAT:
    case builtin_t::FLOAT_FROM_INT:
    case builtin_t::FLOAT_CAST:
    case builtin_t::BACKING_INT:    return true;
    default:                        return false;
    }
}

// A part that a `@[disjoint]` call gave is `#call.slot`, with a `'` for one of an earlier turn
[[nodiscard]] auto is_part(std::string_view step) noexcept -> bool { return step.starts_with('#'); }

// What a parameter only holds a borrow of, by the slot that borrows it
[[nodiscard]] auto is_behind_slot(std::string_view step) -> bool { return step.starts_with('\''); }
// Which slot that is, or the first for any other step
[[nodiscard]] auto slot_behind(std::string_view step) -> u32 {
    u32 slot{0};
    for (const auto digit : is_behind_slot(step) ? step.substr(1) : std::string_view{}) {
        slot = (slot * 10) + static_cast<u32>(digit - '0');
    }
    return slot;
}

// Whether two steps from one place may lead to one part of it
[[nodiscard]] auto may_meet(std::string_view a, std::string_view b) -> bool {
    if (a == b) { return true; }
    if (is_behind_slot(a) || is_behind_slot(b)) { return false; }
    if (is_element(a) && is_element(b)) { return a == ELEMENT || b == ELEMENT; }
    if (is_part(a) && is_part(b)) { return a.substr(0, a.find('.')) != b.substr(0, b.find('.')); }
    // A field is no element, and either may lie in a part or behind a borrow
    const auto unknown{[](std::string_view step) { return is_part(step) || step == THROUGH; }};
    return unknown(a) || unknown(b);
}

[[nodiscard]] auto starts_with(const place_path& path, const place_path& prefix) -> bool {
    return prefix.size() <= path.size() &&
           std::ranges::equal(prefix, gsl::span{path}.first(prefix.size()), may_meet);
}

// Whether two places in one root share anything
[[nodiscard]] auto overlaps(const place_path& a, const place_path& b) -> bool {
    for (usize i{0}; i < std::min(a.size(), b.size()); ++i) {
        if (!may_meet(a[i], b[i])) { return false; }
        // Past a part, the steps no longer say the same of both
        if (a[i] != b[i] && (is_part(a[i]) || is_part(b[i]))) { return true; }
    }
    return true;
}

// One local a place may lie in, and where
struct place_base {
    inst_id                        root;
    place_path                     path{};
    std::vector<stdx::option<u32>> slots{}; // which of the root's slots each of the place's is
    // Whether it is somewhere in the root that a call picked, so its slots aren't known
    bool within{false};
    // Whether it lies behind a borrow that the root only holds, whose owner is someone else
    bool foreign{false};

    [[nodiscard]] auto operator==(const place_base&) const -> bool = default;
};

// What a field's own type says of the memory a slot of it borrows
enum class memory : u8 {
    OWNED,  // the value's, by `'self`
    STATIC, // the program's
};

struct kept_slot {
    memory   of;
    loan_set loans; // what reading it borrows
};

struct lent_place {
    gsl::not_null<const types::type*> type;
    // The local it was named by, then those a borrow it goes through may refer to
    std::vector<place_base> bases;
    // The loans of each borrow it goes through, outermost first
    std::vector<loan_set> via{};
    bool                  through{false};
    bool                  raw{false}; // reached through a raw pointer, which nothing checks
    // How many steps lead to the innermost union whose payload it lies in
    stdx::opt_size payload{};
    // The slots whose memory a field's type settles
    std::vector<stdx::option<kept_slot>> owned{};
};

struct loan {
    inst_id        made;
    place_base     of;
    bool           through{false}; // of what a borrow reaches, which its local doesn't end
    stdx::opt_size payload{};
    // The signature's region of a borrow the caller made, which nothing here ends
    stdx::option<u32> region{};
    bool              writable{true}; // whether the borrow may write
    // Whether it is what memory a parameter gives or owns came from, which nothing writes through
    bool origin{false};
    // Whether it is only that, so that no call it is given to changes anything by it
    bool source_only{false};
    // Whether it is of a slice that a parameter holds, whose memory could be freed
    bool slice{false};
    // What is lent, whose slots the place's are
    stdx::option<const types::type&>     type{};
    std::vector<stdx::option<kept_slot>> owned{};
    // Whether what is lent is what the value holds, by each name the value was reached under
    bool                    contents{false};
    std::vector<place_base> places{};
    // Whether that is just the memory one field owns, not whatever a call gave
    bool exact{false};
    // The borrows it was reached through
    loan_set reached_by{};
    // Whether it is memory taken from an allocator, whose own memory lies in `places`
    bool allocated{false};
    // The loans of the allocator it was taken from
    loan_set sources{};
    // The memory itself, which its name and any copy of it reach
    stdx::option<place_base> piece{};
    // Whether a loop may have made it again while an earlier one was still there
    bool many{false};
    // The loan this is only a part of, which a `@[disjoint]` call split
    stdx::option<u32> part_of{};
};

// What each capture of a closure holds, by the capture
using capture_loans = ankerl::unordered_dense::map<u32, slot_loans>;

// What another thread was given, and where
struct lending {
    inst_id at;
    bool    may_write;
    // What the thread was started by, which it may last only as long as
    stdx::option<inst_id> by{};

    [[nodiscard]] auto operator==(const lending&) const noexcept -> bool = default;
};

// The loan that another lasts as long as, none for the program, and the call that made it
struct keeping {
    stdx::option<u32> by;
    inst_id           at;

    [[nodiscard]] auto operator==(const keeping&) const noexcept -> bool = default;
};

enum class ending_kind : u8 {
    SCOPE,
    MOVED,
    REPLACED, // the union holding it was given another value
    DROPPED,
    INVALIDATED, // a call may have moved or released it
    OVERWRITTEN, // what held it was given another value, which dropped it
    FREED,
    REMADE, // a later turn made another in its place
};

struct ending {
    ending_kind why;
    inst_id     at;
    // The outcome without which it didn't end after all, as a `realloc` that failed frees nothing
    stdx::option<u32> unless{};
    // Whether it is only for whoever called to know of, so nothing has to hold the loan
    bool told{false};

    [[nodiscard]] auto operator==(const ending&) const noexcept -> bool = default;
};

// What it says of others that a value turned out a failure or `false`, then a success or `true`
struct verdict {
    // The outcomes that didn't happen then
    std::array<loan_set, 2> rules_out{};
    // Whether it never turns out that way
    std::array<bool, 2> never{};

    [[nodiscard]] auto says_nothing() const noexcept -> bool {
        return rules_out[0].empty() && rules_out[1].empty() && !never[0] && !never[1];
    }
    // What the opposite of the value says
    [[nodiscard]] auto reversed() const -> verdict {
        return {.rules_out = {rules_out[1], rules_out[0]}, .never = {never[1], never[0]}};
    }
    [[nodiscard]] auto operator==(const verdict&) const -> bool = default;
};

// That the call or the parameter at `of` succeeded, or that it failed
[[nodiscard]] constexpr auto outcome_of(inst_id of, bool held) noexcept -> u32 {
    return (std::to_underlying(of) << 1U) | (held ? 0U : 1U);
}

// Whether `step` names a field, not what a borrow, an element or a part leads to
[[nodiscard]] auto is_field(std::string_view step) -> bool {
    return !step.empty() && step != THROUGH && step != VIEWED && !is_element(step) &&
           !is_part(step) && !is_behind_slot(step);
}

// How many steps of `path` name one place, by fields, borrows and known elements of an array
[[nodiscard]] auto named_steps(const place_path& path) -> usize {
    for (usize i{0}; i < path.size(); ++i) {
        // What a borrow leads to may start further in, so its elements have no fixed numbers
        const bool numbered{is_element(path[i]) && path[i] != ELEMENT && i > 0 &&
                            path[i - 1] != THROUGH};
        if (path[i] != THROUGH && !is_field(path[i]) && !numbered) { return i; }
    }
    return path.size();
}
// Whether `path` names one place in a local
[[nodiscard]] auto is_named_path(const place_path& path) -> bool {
    return !path.empty() && named_steps(path) == path.size();
}

[[nodiscard]] auto joined(const place_path& path, const place_path& more) -> place_path {
    auto out{path};
    out.insert(out.end(), more.begin(), more.end());
    return out;
}

// Whether what lies at `path` lies in what is at `whole`
[[nodiscard]] auto covers(const place_path& whole, const place_path& path) -> bool {
    return whole.size() <= path.size() &&
           std::ranges::equal(whole, gsl::span{path}.first(whole.size()));
}

// The steps of `path` past those of `from`
[[nodiscard]] auto past(const place_path& path, usize from) -> place_path {
    return {path.begin() + static_cast<isize>(std::min(from, path.size())), path.end()};
}

// A loan that one slot of a local holds in this field alone, unless more than one says so
struct placed_loan {
    u32        slot;
    u32        id;
    place_path field;

    [[nodiscard]] auto operator<=>(const placed_loan&) const = default;
};

// A field that holds nothing from before the memory its parameter leads to last changed
struct refill {
    place_path field;
    // The outcome of a call that it is so by, where only that one tells
    stdx::option<u32> on{};

    [[nodiscard]] auto operator==(const refill&) const -> bool = default;
};

// The parameter, and the slot of the borrow that something was changed by, or `ENTRY`
using change_key = std::pair<u32, u32>;
constexpr u32 ENTRY{std::numeric_limits<u32>::max()};
using change_map = ankerl::unordered_dense::map<change_key, std::vector<refill>>;

struct path_state {
    // What a frame that was handed over may change, the values it runs with, and its own borrows
    struct frame {
        std::vector<inst_id> with;
        loan_set             own;

        [[nodiscard]] auto operator==(const frame&) const -> bool = default;
    };

    // The generators and futures that have started, and where each did
    struct started_at {
        started_frames::held_at of;
        inst_id                 at;

        [[nodiscard]] auto operator==(const started_at&) const -> bool = default;
    };

    ankerl::unordered_dense::map<inst_id, slot_loans> held;
    // Where in a local each loan is that isn't just anywhere in it, in order
    ankerl::unordered_dense::map<inst_id, std::vector<placed_loan>> placed;
    // What this frame held as it was last suspended, whose memory may be gone by then
    loan_set crossed;
    // What was read from a parameter before the memory it leads to changed
    loan_set aged;
    // What was stored in each capture, which holds it after the closure returns, in order
    std::vector<std::pair<u32, u32>> stored;
    // The changes by each parameter's borrow since something inside another was borrowed, in order
    std::vector<std::pair<u32, body_borrows::lent_part>> outpaced;
    // The fields refilled since each change, where a parameter's body may have made one
    change_map                                changed;
    ankerl::unordered_dense::map<u32, ending> ended;
    // The loans that another thread may be using
    ankerl::unordered_dense::map<u32, lending> lent;
    // The loans a call gave away for as long as another one lasts
    ankerl::unordered_dense::map<u32, std::vector<keeping>> kept;
    // The loans of threads that were waited for among others, on every path
    loan_set                                 waited;
    ankerl::unordered_dense::map<u32, frame> running;
    // The outcomes that may have happened, and what each local says of them
    loan_set                                       open;
    ankerl::unordered_dense::map<inst_id, verdict> verdicts;
    // The borrows a parameter holds whose memory was freed and nothing stored in its place since
    loan_set dangling;
    // The fields of what a parameter lends that no longer hold what they did, on any path
    std::vector<std::pair<u32, place_path>> rewritten;
    std::vector<started_at>                 started;
    // What each local that is a mutable borrow may lead to by now
    started_frames::aims aims;
    // What each future that hasn't run yet was lent, and may start once it does
    std::vector<std::pair<started_frames::held_at, started_frames::held_at>> owing;

    [[nodiscard]] auto operator==(const path_state&) const -> bool = default;
};

// None where no path arrives
using flow_state = stdx::option<path_state>;

auto place_loan(path_state& state, inst_id local, placed_loan one) -> void {
    auto&      all{state.placed[local]};
    const auto at{std::ranges::lower_bound(all, one)};
    if (at == all.end() || *at != one) { all.insert(at, std::move(one)); }
}

// The fields that both `a` and `b` say were refilled
[[nodiscard]] auto in_both(const std::vector<refill>& a, const std::vector<refill>& b)
    -> std::vector<refill> {
    std::vector<refill> out;
    const auto          add{[&](const auto& from, const auto& in) {
        for (const auto& one : from) {
            for (const auto& other : in) {
                if (!covers(other.field, one.field)) { continue; }
                if (one.on && other.on && one.on != other.on) { continue; }
                refill both{.field = one.field, .on = one.on ? one.on : other.on};
                if (!std::ranges::contains(out, both)) { out.emplace_back(std::move(both)); }
            }
        }
    }};
    add(a, b);
    add(b, a);
    std::ranges::sort(out, [](const refill& x, const refill& y) {
        const auto key{
            [](const refill& r) { return std::tuple{r.field, r.on ? u64{*r.on} + 1 : u64{0}}; }};
        return key(x) < key(y);
    });
    return out;
}

// What a value that is `a` where `a_open` may have happened, or else `b`, says of the outcomes
[[nodiscard]] auto
join(const verdict& a, const loan_set& a_open, const verdict& b, const loan_set& b_open)
    -> verdict {
    if (a == b && a_open == b_open) { return a; }
    verdict out;
    for (usize how{0}; how < out.never.size(); ++how) {
        out.never[how] = a.never[how] && b.never[how];
        const auto ruled_out{[&](const verdict& by, const loan_set& open, u32 id) {
            return by.never[how] || std::ranges::binary_search(by.rules_out[how], id) ||
                   !std::ranges::binary_search(open, id);
        }};
        loan_set   all{a_open};
        add_loans(all, b_open);
        add_loans(all, a.rules_out[how]);
        add_loans(all, b.rules_out[how]);
        std::erase_if(
            all, [&](u32 id) { return !ruled_out(a, a_open, id) || !ruled_out(b, b_open, id); });
        out.rules_out[how] = std::move(all);
    }
    return out;
}

[[nodiscard]] auto holds_at(const path_state& state, inst_id local, u32 slot, u32 id) -> bool {
    const auto held{state.held.find(local)};
    return held != state.held.end() && slot < held->second.size() &&
           std::ranges::binary_search(held->second[slot], id);
}

[[nodiscard]] auto is_placed(const path_state& state, inst_id local, u32 slot, u32 id) -> bool {
    const auto all{state.placed.find(local)};
    return all != state.placed.end() && std::ranges::any_of(all->second, [&](const auto& one) {
               return one.slot == slot && one.id == id;
           });
}

// What either path has in some field is there, unless the other may have it anywhere
auto join_placed(path_state& a, const path_state& b) -> void {
    for (auto& [local, all] : a.placed) {
        std::erase_if(all, [&](const placed_loan& one) {
            return holds_at(b, local, one.slot, one.id) && !is_placed(b, local, one.slot, one.id);
        });
    }
    for (const auto& [local, all] : b.placed) {
        for (const auto& one : all) {
            const bool anywhere{holds_at(a, local, one.slot, one.id) &&
                                !is_placed(a, local, one.slot, one.id)};
            if (!anywhere) { place_loan(a, local, one); }
        }
    }
    std::erase_if(a.placed, [](const auto& entry) { return entry.second.empty(); });
}

// Those a suspended frame held that something here still does
[[nodiscard]] auto still_crossed(const path_state& state) -> loan_set {
    loan_set out;
    if (state.crossed.empty()) { return out; }
    for (const auto& [local, slots] : state.held) {
        for (const auto& slot : slots) {
            std::ranges::set_intersection(slot, state.crossed, std::back_inserter(out));
        }
    }
    std::ranges::sort(out);
    const auto [last, end]{std::ranges::unique(out)};
    out.erase(last, end);
    return out;
}

// A field is refilled where it was on each path that made the change
auto join_changed(path_state& a, const path_state& b) -> void {
    for (const auto& [key, theirs] : b.changed) {
        const auto [mine, fresh]{a.changed.try_emplace(key, theirs)};
        if (!fresh && mine->second != theirs) { mine->second = in_both(mine->second, theirs); }
    }
}

template <typename T> auto insert_sorted(std::vector<T>& all, const T& one) -> void {
    const auto at{std::ranges::lower_bound(all, one)};
    if (at == all.end() || *at != one) { all.insert(at, one); }
}

[[nodiscard]] auto join(flow_state a, const flow_state& b) -> flow_state {
    if (!a) { return b; }
    if (!b) { return a; }
    std::erase_if(a->verdicts, [&](auto& entry) {
        const auto theirs{b->verdicts.find(entry.first)};
        if (theirs == b->verdicts.end()) { return true; }
        entry.second = join(entry.second, a->open, theirs->second, b->open);
        return entry.second.says_nothing();
    });
    add_loans(a->open, b->open);
    add_loans(a->dangling, b->dangling);
    add_loans(a->aged, b->aged);
    for (const auto& one : b->stored) { insert_sorted(a->stored, one); }
    for (const auto& one : b->outpaced) {
        const auto at{std::ranges::lower_bound(a->outpaced, one)};
        if (at == a->outpaced.end() || *at != one) { a->outpaced.insert(at, one); }
    }
    a->crossed = still_crossed(*a);
    add_loans(a->crossed, still_crossed(*b));
    join_placed(*a, *b);
    join_changed(*a, *b);
    for (const auto& [local, slots] : b->held) {
        auto& mine{a->held[local]};
        if (mine.size() < slots.size()) { mine.resize(slots.size()); }
        for (usize i{0}; i < slots.size(); ++i) { add_loans(mine[i], slots[i]); }
    }
    // What ended on one path has ended
    for (const auto& [id, how] : b->ended) {
        const auto [mine, fresh]{a->ended.try_emplace(id, how)};
        if (!fresh && mine->second.unless != how.unless) { mine->second.unless.reset(); }
    }
    for (const auto& [id, how] : b->lent) { a->lent.try_emplace(id, how); }
    std::erase_if(a->waited, [&](u32 id) { return !std::ranges::binary_search(b->waited, id); });
    std::erase_if(a->rewritten,
                  [&](const auto& one) { return !std::ranges::contains(b->rewritten, one); });
    for (const auto& one : b->started) {
        const bool known{std::ranges::contains(a->started, one.of, &path_state::started_at::of)};
        if (!known) { a->started.emplace_back(one); }
    }
    for (const auto& one : b->aims) {
        if (!std::ranges::contains(a->aims, one)) { a->aims.emplace_back(one); }
    }
    for (const auto& one : b->owing) {
        if (!std::ranges::contains(a->owing, one)) { a->owing.emplace_back(one); }
    }
    for (const auto& [id, with] : b->running) {
        auto& mine{a->running[id]};
        for (const auto root : with.with) {
            if (!std::ranges::contains(mine.with, root)) { mine.with.emplace_back(root); }
        }
        add_loans(mine.own, with.own);
    }
    for (const auto& [id, how] : b->kept) {
        auto& mine{a->kept[id]};
        for (const auto& one : how) {
            if (!std::ranges::contains(mine, one)) { mine.emplace_back(one); }
        }
    }
    return a;
}

// Forgets the endings of loans nothing holds any more, which another path may have made again
auto settle(flow_state& state, const slot_loans& yielded = {}) -> void {
    if (!state || state->ended.empty()) { return; }
    auto live{all_of(yielded)};
    for (const auto& [local, slots] : state->held) {
        for (const auto& slot : slots) { add_loans(live, slot); }
    }
    for (const auto& [id, how] : state->kept) {
        add_loans(live, {id});
        for (const auto& one : how) {
            if (one.by) { add_loans(live, {*one.by}); }
        }
    }
    for (const auto& [slot, id] : state->stored) { add_loans(live, {id}); }
    std::erase_if(state->ended, [&](const auto& entry) {
        return !entry.second.told && !std::ranges::binary_search(live, entry.first);
    });
}

// Declarations nested in a body, which run as bodies of their own or not at all
[[nodiscard]] constexpr auto is_nested(tag t) noexcept -> bool {
    switch (t) {
    case tag::func:
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl:
    case tag::impl_decl:
    case tag::type_of:
    case tag::probe:
    // What is known at compile time borrows only from the program
    case tag::const_local:
    case tag::alloc_comptime: return true;
    default:                  return false;
    }
}

[[nodiscard]] constexpr auto is_local(tag t) noexcept -> bool {
    return t == tag::alloc_mut || t == tag::let_value || t == tag::param || t == tag::bind;
}

[[nodiscard]] constexpr auto borrows(modifier how) noexcept -> bool {
    return how == modifier::REF || how == modifier::MUT_REF || how == modifier::POLY_REF;
}

// Whether a value of `type` may hold memory of its own that a borrow can reach into
[[nodiscard]] auto may_own(const types::type& type) -> bool {
    // A pointer or a slice by itself owns nothing it points to
    if (type.get_kind() == types::type_kind::POINTER ||
        type.get_kind() == types::type_kind::SLICE) {
        return false;
    }
    std::vector<gsl::not_null<const types::type*>>                  pending{&type};
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (!seen.insert(at).second) { continue; }
        const auto& data{at->get_data()};
        const auto  fields{[&](const auto& all) {
            for (const auto field : all) {
                if (field) { pending.emplace_back(field.get()); }
            }
        }};
        switch (at->get_kind()) {
        case types::type_kind::POINTER:
        case types::type_kind::SLICE:
        case types::type_kind::DYN:
        case types::type_kind::FRAME:
        case types::type_kind::OPAQUE:  return true;
        default:                        break;
        }
        if (const auto array{data.as_opt<types::array>()}) {
            pending.emplace_back(&array->underlying);
        } else if (const auto reference{data.as_opt<types::reference>()}) {
            pending.emplace_back(&reference->underlying);
        } else if (const auto st{data.as_opt<types::struct_t>()}) {
            fields(st->fields);
        } else if (const auto un{data.as_opt<types::union_t>()}) {
            fields(un->fields);
        }
    }
    return false;
}

} // namespace

namespace {

auto report_crossing(compilation&     c,
                     const unit&      u,
                     const source&    src,
                     const instance&  called,
                     std::string_view shown) -> void {
    c.report_borrow(
        u,
        src,
        sema::error::BORROW_OUTLIVED,
        fmt::format("`{}` is given {} twice, and by one it reads what the other let it change in "
                    "the meantime; pass a clone for one of them",
                    called.source_name.empty() ? called.symbol : called.source_name,
                    shown),
        {},
        {});
}

// Goes on from what each body in a cycle was found to read past a change to those that call it
auto settle_crossings(compilation& c) -> void {
    auto& calls{c.crossing_calls()};
    if (calls.empty()) { return; }
    using lent_part = body_borrows::lent_part;
    const auto places{[](const crossing_call& call, const lent_part& by) {
        std::vector<gsl::not_null<const crossing_call::place*>> out;
        for (const auto& one : call.given) {
            if (one.param == by.param && one.slot == by.slot) { out.emplace_back(&one); }
        }
        return out;
    }};
    const auto inside{[](const crossing_call::place& at, const lent_part& by) {
        auto part{*at.part};
        if (at.whole) { part.field.insert(part.field.end(), by.field.begin(), by.field.end()); }
        return part;
    }};
    for (bool grew{true}; grew;) {
        grew = false;
        for (auto& call : calls) {
            const auto found{c.borrows_of(*call.called)};
            if (!found || call.seen >= found->crossings.size()) { continue; }
            const std::vector<body_borrows::crossing> crossings{
                found->crossings.begin() + static_cast<isize>(call.seen), found->crossings.end()};
            // A caller still being read takes them once it is done
            if (!call.caller || c.borrows_of(*call.caller)) { call.seen += crossings.size(); }
            for (const auto& [read, changed] : crossings) {
                const auto theirs{places(call, changed)};
                for (const auto& x : places(call, read)) {
                    for (const auto& y : theirs) {
                        if (x->root == y->root &&
                            overlaps(joined(x->path, read.field), joined(y->path, changed.field))) {
                            report_crossing(c, *call.u, call.src, *call.called, x->name);
                            continue;
                        }
                        const auto known{call.caller ? c.borrows_of(*call.caller) : stdx::none};
                        if (!known || !x->part || !y->part ||
                            (x->part->param == y->part->param && x->part->slot == y->part->slot)) {
                            continue;
                        }
                        const body_borrows::crossing one{.read    = inside(*x, read),
                                                         .changed = inside(*y, changed)};
                        if (std::ranges::contains(known->crossings, one)) { continue; }
                        auto more{*known};
                        more.crossings.emplace_back(one);
                        c.set_borrows(*call.caller, std::move(more));
                        grew = true;
                    }
                }
            }
        }
    }
    // With no other body being read, each is known in full
    if (c.open_body_count() <= 1) { calls.clear(); }
}

} // namespace

// Walks a function's analyzed body in order, tracking which borrows each local may carry
class borrow_check {
  public:
    explicit borrow_check(analyzer&                                    a,
                          stdx::option<const comp::signature_regions&> apart = stdx::none) noexcept
        : a_{a}, mod_{a.mod()}, regions_{a.comp_}, apart_{apart} {}

    auto run(gsl::span<const inst_id> body) -> void {
        path_state in;
        receive(in);
        starts_.emplace(a_, body);
        own_borrows_.starts = starts_->started_params(body);
        own_borrows_.ends   = starts_->ended_params(body);
        {
            ankerl::unordered_dense::map<inst_id, std::pair<usize, usize>> made;
            std::vector<std::pair<inst_id, usize>>                         open;
            note_uses(body, made, open);
        }
        auto walked_to{walk(body, std::move(in))};
        if (auto& end{walked_to.state}) {
            state_ = std::move(*end);
            // The function that is given a default uses it once the default's own locals are gone
            if (a_.in_default_ && !body.empty()) { use(body.back(), walked_to.yielded); }
            if (!body.empty()) { note_verdict(body.back(), {}); }
            note_lent();
        }
        own_borrows_.apart = apart_.has_value();
        if (a_.fn_) {
            a_.comp_.set_borrows(*a_.fn_, std::move(own_borrows_));
            for (auto& call : a_.comp_.crossing_calls()) {
                if (call.called.get() == a_.fn_.get()) { call.seen = 0; }
            }
        }
        if (!apart_) { settle_crossings(a_.comp_); }
    }

  private:
    // A value whose type comes from where it goes, whose parts are laid out there
    struct shape {
        slot_loans                                 loans{};
        std::vector<std::pair<std::string, shape>> fields{};
        std::vector<shape>                         either{}; // what each path gave
        // Whether nothing tells which slot each of `loans` is in
        bool merged{false};
        // The closure it is, whose captures a `dyn Fn` made of it points at
        stdx::option<ref> closure{};
        // The type that `loans` are laid out for, where that is known
        stdx::option<const types::type&> type{};
    };

    struct walked {
        flow_state         state;
        slot_loans         yielded{};
        std::vector<shape> shapes{};
        verdict            says{};
    };

    // A construct whose captures a `bind` inside it takes, and what each is taken from
    struct capture_source {
        std::vector<ref> from;
        bool             iterates{false};
        // What names the value each iterator's `next` gave
        std::vector<stdx::option<inst_id>> items{};
        // The patterns of the arm a `match` took, and what they call each of several values
        gsl::span<const ref>          patterns{};
        std::vector<std::string_view> names{};
    };

    // A block or loop a `break` or `continue` may leave for, and how many bodies were open there
    struct jump_target {
        inst_id inst;
        usize   open;
    };

  private:
    // Gives each parameter the loans its caller made, one for each of its slots
    auto receive(path_state& in) -> void {
        // A `test`'s body has no signature
        if (!a_.fn_ || mod_.tag_of(a_.fn_->func) != tag::func) { return; }
        sig_ = apart_ ? apart_ : regions_.known_signature(*a_.fn_);
        if (!sig_) { return; }
        for (usize i{0}; i < sig_->params.size(); ++i) {
            const auto& param{sig_->params[i]};
            const auto  type{type_of(inst_ref(param.inst))};
            check_mark(param);
            if (type) { receive_verdict(in, param.inst, *type); }
            if (!type || slot_count(*type) != param.slots.size()) { continue; }
            params_.try_emplace(param.inst, i);
            if (types::pointee_of(*type)) { in.changed[{static_cast<u32>(i), ENTRY}]; }

            auto& held{in.held[param.inst]};
            for (u32 s{0}; s < param.slots.size(); ++s) {
                std::vector<stdx::option<u32>> reached;
                for (u32 k{0}; k < param.slots[s].reaches; ++k) { reached.emplace_back(s + 1 + k); }
                const auto  parts{regions_.parts_holding(*type, s)};
                const auto& borrow{parts.back().first->get_data()};
                const auto  ref_to{borrow.as_opt<types::reference>()};
                const auto  view_of{borrow.as_opt<types::slice>()};
                const bool  foreign{s > 0 || type->get_kind() != types::type_kind::REFERENCE};
                const auto behind{foreign ? a_.comp_.lasting_name(fmt::format("'{}", s)) : THROUGH};
                held.emplace_back(loan_set{static_cast<u32>(loans_.size())});
                loans_.emplace_back<loan>({
                    .made        = param.inst,
                    .of          = {.root    = param.inst,
                                    .path    = {behind},
                                    .slots   = std::move(reached),
                                    .foreign = foreign},
                    .through     = true,
                    .region      = param.regions[s],
                    .writable    = may_write(*parts.back().first),
                    .origin      = param.slots[s].allocates ||
                                   param.slots[s].what == comp::region_slot::kind::ORIGIN,
                    .source_only = (param.slots[s].allocates ||
                                    param.slots[s].what == comp::region_slot::kind::ORIGIN) &&
                                   (param.slots[s].is_phantom || !param.slots[s].writes),
                    .slice       = holds_slice(parts),
                    .type        = ref_to    ? stdx::option<const types::type&>{ref_to->underlying}
                                   : view_of ? stdx::option<const types::type&>{view_of->underlying}
                                             : stdx::none,
                });
            }
        }
    }

    // Whether a `type` may be a failure or `false`, or is a borrow of one that can't change it
    [[nodiscard]] auto may_say(const types::type& type) const -> bool {
        const auto borrow{type.get_data().as_opt<types::reference>()};
        if (borrow && !type.is_constant()) { return false; }
        const auto& of{borrow ? borrow->underlying : type};
        return of.get_kind() == types::type_kind::BOOL || regions_.may_fail(of);
    }

    // Whether the slot that `parts` lead to is of a slice, or of a field that is one
    [[nodiscard]] auto holds_slice(const auto& parts) -> bool {
        const auto& [part, index]{parts.back()};
        if (part->get_kind() == types::type_kind::SLICE) { return true; }
        const auto st{part->get_data().template as_opt<types::struct_t>()};
        for (usize f{0}; st && f < st->fields.size(); ++f) {
            const auto field{st->fields[f]};
            if (!field || field->get_kind() != types::type_kind::SLICE) { continue; }
            if (std::ranges::contains(slots_within(*part, f), stdx::option<u32>{index})) {
                return true;
            }
        }
        return false;
    }

    // Starts with a parameter that may be a failure or a success, for what the result says of it
    auto receive_verdict(path_state& in, inst_id param, const types::type& type) -> void {
        if (a_.fn_->generator || !may_say(type)) { return; }
        const auto held{outcome_of(param, true)};
        const auto failed{outcome_of(param, false)};
        add_loans(in.open, {held, failed});
        in.verdicts.try_emplace(param, verdict{.rules_out = {loan_set{held}, loan_set{failed}}});
    }

    // Refuses a mark on what isn't the caller's, which an alias or a computed type shows only here
    auto check_mark(const comp::signature_regions::parameter& param) -> void {
        auto rec{a_.record(param.inst)};
        rec.skip_str().skip_body().skip_body();
        const auto bits{rec.u32_field()};
        const bool marked{(bits & (flags::PARAM_ENDS_CONTENTS | flags::PARAM_INVALIDATES)) != 0};
        if ((bits & flags::PARAM_ON_SUCCESS) != 0) { return check_on_success(param); }
        // One known at compile time has no slots at all, and a pack those of each of its values
        const auto lent{[&] {
            if (!param.type) {
                return std::ranges::any_of(param.slots, [](const comp::region_slot& slot) {
                    return slot.what == comp::region_slot::kind::BORROW && slot.writes;
                });
            }
            if (param.type->get_kind() == types::type_kind::SLICE ||
                (param.type->get_kind() == types::type_kind::REFERENCE &&
                 !param.type->is_constant())) {
                return true;
            }
            // What it holds a `&mut` to is the caller's too
            return (bits & flags::PARAM_INVALIDATES) != 0 &&
                   std::ranges::any_of(param.slots, &comp::region_slot::writes);
        }};
        const bool empty{(bits & flags::PARAM_PACK) != 0 && param.regions.empty() &&
                         a_.fn_->params.empty()};
        if (!marked || (bits & flags::PARAM_SELF) != 0 || empty || lent()) { return; }
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(param.inst),
            sema::error::ILLEGAL_ATTRIBUTE,
            "`@[invalidates]` and `@[releases]` go on a method, or on a parameter that is a "
            "`&mut` or a slice, or holds a `&mut`, whose argument stays the caller's");
    }

    // The type of what a call of this function gives, once awaited
    [[nodiscard]] auto given_type() const -> stdx::option<const types::type&> {
        if (!a_.fn_->generator) { return *a_.fn_->return_type; }
        const bool async{a_.fn_->generator->kind == frame_kind::ASYNC};
        return async ? stdx::option<const types::type&>{*a_.fn_->generator->yields} : stdx::none;
    }

    // Refuses `@[releases(.on_success)]` on what isn't a slice, or where nothing can fail
    auto check_on_success(const comp::signature_regions::parameter& param) -> void {
        const auto gives{given_type()};
        const bool slice{param.type && param.type->get_kind() == types::type_kind::SLICE};
        const bool tells{gives && regions_.may_fail(*gives)};
        if (slice && tells) { return; }
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(param.inst),
            sema::error::ILLEGAL_ATTRIBUTE,
            slice ? "`@[releases(.on_success)]` needs a function that returns a `Result` or an "
                    "`Option`, whose caller learns from it whether the memory is gone"
                  : "`@[releases(.on_success)]` goes on a parameter that is a slice, whose memory "
                    "the caller keeps where the call fails");
    }

    [[nodiscard]] auto type_of(ref r) const -> stdx::option<const types::type&> {
        if (const auto type{a_.type_held(r)}) { return type; }
        return a_.pack_type(r);
    }
    [[nodiscard]] auto slot_count(const types::type& t) -> usize { return regions_.slot_count(t); }

    template <typename OnRef, typename OnBody>
    auto each_operand(inst_id inst, const OnRef& on_ref, const OnBody& on_body) const -> void {
        uir::each_operand(mod_, inst, on_ref, on_body);
    }

    // Follows `t`'s references to what a field or an element is taken from
    auto deref(lent_place& p) -> void {
        if (const auto pointer{p.type->get_data().as_opt<types::pointer>()}) {
            p.raw  = true;
            p.type = &pointer->underlying;
            p.owned.clear();
            for (auto& base : p.bases) {
                base.path.emplace_back(THROUGH);
                base.slots.assign(slot_count(*p.type), stdx::none);
            }
            p.through = true;
            return;
        }
        const auto reference{p.type->get_data().as_opt<types::reference>()};
        if (!reference) { return; }
        enter_borrow(p, reference->underlying, THROUGH);
    }

    // Whether what a borrow of a `lent` reaches has its slots, as an array's elements do
    [[nodiscard]] static auto lays_out(stdx::option<const types::type&> lent,
                                       const types::type&               reached) -> bool {
        while (lent && !types::is_same_unqualified(*lent, reached)) {
            const auto array{lent->get_data().as_opt<types::array>()};
            if (!array) { return false; }
            lent.emplace(array->underlying);
        }
        return lent.has_value();
    }

    // Goes through the borrow in the place's first slot, to `reached`
    auto enter_borrow(lent_place& p, const types::type& reached, std::string_view step) -> void {
        note_read(p);
        const auto loans{first_slot(p)};
        const bool own{!p.owned.empty() && p.owned.front() && p.owned.front()->of == memory::OWNED};
        if (!p.owned.empty()) { p.owned.erase(p.owned.begin()); }
        for (auto& base : p.bases) {
            base.foreign = base.foreign || (!own && (p.through || !base.path.empty()));
            base.path.emplace_back(step);
            if (!base.slots.empty()) { base.slots.erase(base.slots.begin()); }
        }
        // Whatever is lent is reached under its own name too
        const auto count{slot_count(reached)};
        const auto whole{split_in(loans)};
        for (const auto id : loans) {
            if (std::ranges::binary_search(whole, id)) { continue; }
            if (loans_[id].piece) {
                auto memory{*loans_[id].piece};
                if (is_element(step)) { memory.path.emplace_back(step); }
                memory.foreign = true;
                memory.slots.assign(count, stdx::none);
                p.bases.emplace_back(std::move(memory));
                continue;
            }
            if (loans_[id].contents) { continue; }
            auto lent{loans_[id].of};
            // A call may give a borrow of only a part of what it was lent
            const bool same{lays_out(loans_[id].type, reached)};
            // A trait object is all of the value it was made of, though not laid out as it
            const bool object{reached.get_kind() == types::type_kind::DYN};
            if (!same && !object && !lent.within && loans_[id].type) {
                std::ranges::move(picked_from(lent, *loans_[id].type, reached),
                                  std::back_inserter(p.bases));
                continue;
            }
            lent.within = lent.within || (!same && !object);
            if (!same || lent.within) {
                lent.slots.clear();
            } else if (is_element(step)) {
                lent.path.emplace_back(step);
            }
            const auto& owned{loans_[id].owned};
            for (usize i{0}; !lent.within && i < owned.size(); ++i) {
                if (p.owned.size() < owned.size()) { p.owned.resize(owned.size()); }
                if (owned[i] && !p.owned[i]) { p.owned[i] = owned[i]; }
            }
            lent.slots.resize(count);
            for (auto& other : same ? loans_[id].places : std::vector<place_base>{}) {
                if (is_element(step)) { other.path.emplace_back(step); }
                other.slots.assign(count, stdx::none);
                p.bases.emplace_back(std::move(other));
            }
            p.bases.emplace_back(std::move(lent));
        }
        p.via.emplace_back(loans);
        p.through = true;
        p.payload.reset();
        p.type = &reached;
    }

    // Where a `reached` that a call picked may lie, in `from` of type `whole` or what that borrows
    [[nodiscard]] auto picked_from(const place_base&  from,
                                   const types::type& whole,
                                   const types::type& reached) -> std::vector<place_base> {
        struct part {
            gsl::not_null<const types::type*> type;
            std::vector<stdx::option<u32>>    slots;
        };
        std::vector<place_base>           out;
        ankerl::unordered_dense::set<u32> seen_loans;
        const auto                        look_in{[&](const auto&        self,
                                                      const place_base&  base,
                                                      const types::type& type) -> void {
            std::vector<u32>                                                lent;
            ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
            std::vector<part> pending{{&type, base.slots}};
            const auto        borrowed_in{[&](const stdx::option<u32>& slot) {
                const auto held{slot ? held_by(base.root) : stdx::none};
                if (!held || *slot >= held->size()) { return; }
                lent.insert(lent.end(), (*held)[*slot].begin(), (*held)[*slot].end());
            }};
            while (!pending.empty()) {
                const auto at{std::move(pending.back())};
                pending.pop_back();
                if (types::is_same_unqualified(*at.type, reached)) {
                    auto found{base};
                    found.path.emplace_back(picked_step(type, reached));
                    found.within = true;
                    found.slots  = at.slots;
                    found.slots.resize(slot_count(reached));
                    if (!std::ranges::contains(out, found)) { out.emplace_back(std::move(found)); }
                    continue;
                }
                if (!seen.insert(at.type).second) { continue; }
                const auto& data{at.type->get_data()};
                if (const auto array{data.as_opt<types::array>()}) {
                    pending.emplace_back<part>({&array->underlying, at.slots});
                    continue;
                }
                if (data.is<types::reference>() || data.is<types::slice>()) {
                    if (!at.slots.empty()) { borrowed_in(at.slots.front()); }
                    continue;
                }
                const auto st{data.as_opt<types::struct_t>()};
                const auto un{data.as_opt<types::union_t>()};
                const auto fields{st ? st->fields : un ? un->fields : decltype(st->fields){}};
                for (usize i{0}; i < fields.size(); ++i) {
                    if (!fields[i]) { continue; }
                    std::vector<stdx::option<u32>> slots;
                    for (const auto slot : slots_within(*at.type, i)) {
                        slots.emplace_back(slot && *slot < at.slots.size() ? at.slots[*slot]
                                                                           : stdx::option<u32>{});
                    }
                    pending.emplace_back<part>({fields[i].get(), std::move(slots)});
                }
                // What a type keeps behind a raw pointer shows only in what it was made with
                const auto n{a_.comp_.nominal_of(*at.type)};
                if (!n) { continue; }
                for (usize s{0}; s < comp::region_slots::declared_count(*n) && s < at.slots.size();
                     ++s) {
                    borrowed_in(at.slots[s]);
                }
                usize first{regions_.own_count(*n)};
                for (const auto arg : regions_.type_arguments(*n)) {
                    std::vector<stdx::option<u32>> slots;
                    for (usize s{0}; s < slot_count(*arg); ++s, ++first) {
                        slots.emplace_back(first < at.slots.size() ? at.slots[first]
                                                                   : stdx::option<u32>{});
                    }
                    pending.emplace_back<part>({arg, std::move(slots)});
                }
            }
            for (const auto id : lent) {
                const auto& next{loans_[id]};
                if (next.contents || !next.type || !seen_loans.insert(id).second) { continue; }
                const auto to{next.of};
                self(self, to, *next.type);
            }
        }};
        look_in(look_in, from, whole);
        if (out.empty()) {
            auto somewhere{from};
            somewhere.path.emplace_back(picked_step(whole, reached));
            somewhere.within = true;
            somewhere.slots.assign(slot_count(reached), stdx::none);
            out.emplace_back(std::move(somewhere));
        }
        return out;
    }

    // The step from a `whole` to a `part` somewhere in it
    [[nodiscard]] auto picked_step(const types::type& whole, const types::type& part)
        -> std::string_view {
        const std::pair step{gsl::not_null{&whole}, gsl::not_null{&part}};
        const auto      at{std::ranges::find(picked_, step)};
        const auto      index{at - picked_.begin()};
        if (at == picked_.end()) { picked_.emplace_back(step); }
        return a_.comp_.lasting_name(fmt::format("~{}", index));
    }
    [[nodiscard]] static auto is_picked(std::string_view step) -> bool {
        return step.starts_with('~');
    }

    // Whether a value of `whole` may have a `part` in it
    [[nodiscard]] auto has_part(const types::type& whole, const types::type& part) -> bool {
        std::vector<gsl::not_null<const types::type*>>                  pending{&whole};
        ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
        while (!pending.empty()) {
            const auto at{pending.back()};
            pending.pop_back();
            if (types::is_same_unqualified(*at, part)) { return true; }
            if (!seen.insert(at).second) { continue; }
            const auto& data{at->get_data()};
            if (const auto array{data.as_opt<types::array>()}) {
                pending.emplace_back(&array->underlying);
            }
            const auto st{data.as_opt<types::struct_t>()};
            const auto un{data.as_opt<types::union_t>()};
            for (const auto field : st ? st->fields : un ? un->fields : decltype(st->fields){}) {
                if (field) { pending.emplace_back(field.get()); }
            }
            if (const auto n{a_.comp_.nominal_of(*at)}) {
                for (const auto arg : regions_.type_arguments(*n)) { pending.emplace_back(arg); }
            }
        }
        return false;
    }

    // Whether two places in one root meet where a call picked at least one of them, by their types
    [[nodiscard]] auto may_be_picked(const place_path& a, const place_path& b, usize at) -> bool {
        const auto& picked{is_picked(a[at]) ? a : b};
        const auto& other{is_picked(a[at]) ? b : a};
        usize       index{0};
        for (const auto digit : picked[at].substr(1)) {
            index = (index * 10) + static_cast<usize>(digit - '0');
        }
        const auto [whole, part]{picked_[index]};
        if (is_picked(other[at])) {
            usize theirs{0};
            for (const auto digit : other[at].substr(1)) {
                theirs = (theirs * 10) + static_cast<usize>(digit - '0');
            }
            const auto to{picked_[theirs].second};
            return has_part(*part, *to) || has_part(*to, *part);
        }
        // The other one is written out, so its steps lead to a type
        gsl::not_null<const types::type*> type{whole};
        for (const auto step : gsl::span{other}.subspan(at)) {
            if (types::is_same_unqualified(*type, *part)) { return true; }
            const auto& data{type->get_data()};
            const auto  st{data.as_opt<types::struct_t>()};
            const auto  un{data.as_opt<types::union_t>()};
            const auto  array{data.as_opt<types::array>()};
            if (array && is_element(step)) {
                type = &array->underlying;
                continue;
            }
            const auto index_in{st   ? index_of(st->field_names, step)
                                : un ? index_of(un->field_names, step)
                                     : stdx::none};
            const auto field{!index_in ? stdx::none
                             : st      ? st->fields[*index_in]
                                       : un->fields[*index_in]};
            if (!field) { return true; }
            type = field.get();
        }
        return has_part(*type, *part);
    }

    // Whether `path` may lie in what `base` leads to
    [[nodiscard]] auto lies_in(const place_path& path, const place_path& base) -> bool {
        for (usize i{0}; i < base.size(); ++i) {
            if (i >= path.size()) { return false; }
            if (is_picked(path[i]) || is_picked(base[i])) { return may_be_picked(path, base, i); }
            if (!may_meet(path[i], base[i])) { return false; }
        }
        return true;
    }

    // The loans in `loans` that others among them are parts of
    [[nodiscard]] auto split_in(const loan_set& loans) const -> loan_set {
        loan_set whole;
        for (const auto id : loans) {
            if (const auto& of{loans_[id].part_of}) { add_loans(whole, {*of}); }
        }
        return whole;
    }

    [[nodiscard]] auto first_slot(const lent_place& p) -> loan_set {
        const auto read{loans_at(p)};
        return read.empty() ? loan_set{} : read.front();
    }

    // The place `p`'s field `name`, none when that is no field of its type
    [[nodiscard]] auto field_of(lent_place p, std::string_view name) -> stdx::option<lent_place> {
        for (usize hops{0}; hops < 2; ++hops) {
            const auto kind{p.type->get_kind()};
            if (kind == types::type_kind::REFERENCE || kind == types::type_kind::POINTER) {
                deref(p);
            }
        }
        const auto& data{p.type->get_data()};
        const auto  st{data.as_opt<types::struct_t>()};
        const auto  un{data.as_opt<types::union_t>()};
        if (!st && !un) { return stdx::none; }
        const auto names{st ? st->field_names : un->field_names};
        const auto fields{st ? st->fields : un->fields};
        const auto index{index_of(names, name)};
        if (!index || *index >= fields.size() || !fields[*index]) { return stdx::none; }
        const auto& type{*fields[*index]};

        const auto                           from{slots_within(*p.type, *index)};
        const auto                           own{owned_within(*p.type, *index)};
        std::vector<stdx::option<kept_slot>> owned;
        for (usize i{0}; i < from.size(); ++i) {
            auto& slot{owned.emplace_back()};
            if (i < own.size() && own[i]) {
                const bool holds{*own[i] == memory::OWNED};
                slot.emplace(kept_slot{*own[i],
                                       holds ? holder_loans(p, static_cast<u32>(i), names[*index])
                                             : loan_set{}});
            } else if (from[i] && *from[i] < p.owned.size()) {
                slot = p.owned[*from[i]];
            }
        }
        p.owned = std::move(owned);
        for (auto& base : p.bases) {
            if (un && !un->is_untagged) { p.payload = base.path.size(); }
            base.path.emplace_back(names[*index]);
            std::vector<stdx::option<u32>> slots;
            slots.reserve(from.size());
            for (const auto slot : from) {
                slots.emplace_back(slot && *slot < base.slots.size() ? base.slots[*slot]
                                                                     : stdx::option<u32>{});
            }
            base.slots = std::move(slots);
        }
        // Steps are counted along the place's own name
        if (un && !un->is_untagged) { p.payload = p.bases.front().path.size() - 1; }
        p.type = &type;
        return p;
    }

    // Which of `owner`'s slots each slot of its field `index` is, none for one it doesn't hold
    [[nodiscard]] auto slots_within(const types::type& owner, usize index)
        -> std::vector<stdx::option<u32>> {
        const auto st{owner.get_data().as_opt<types::struct_t>()};
        if (st && st->is_anonymous) {
            u32 first{0};
            for (usize i{0}; i < index; ++i) {
                if (st->fields[i]) { first += static_cast<u32>(slot_count(*st->fields[i])); }
            }
            std::vector<stdx::option<u32>> out;
            for (u32 i{0}; i < slot_count(*st->fields[index]); ++i) { out.emplace_back(first + i); }
            return out;
        }
        const auto n{a_.comp_.nominal_of(owner)};
        if (!n) { return {}; }
        const auto                     own{regions_.own_terms(*n)};
        std::vector<stdx::option<u32>> out;
        for (const auto& term : regions_.field_terms(*n, index)) {
            using kind = comp::region_term::kind;
            const bool unnamed{term.what == kind::UNWRITTEN || term.what == kind::LOST};
            const bool owns{term.what == kind::SELF || term.what == kind::ORIGIN};
            const auto found{std::ranges::find_if(own, [&](const comp::region_term& held) {
                return unnamed ? held.what == kind::HIDDEN
                       : owns  ? held.what == kind::ORIGIN
                               : held.same_region(term);
            })};
            out.emplace_back(found == own.end()
                                 ? stdx::option<u32>{}
                                 : stdx::option<u32>{static_cast<u32>(found - own.begin())});
        }
        return out;
    }

    // Whose memory each slot of `owner`'s field `index` is, where its type settles that
    [[nodiscard]] auto owned_within(const types::type& owner, usize index)
        -> std::vector<stdx::option<memory>> {
        using kind = comp::region_term::kind;
        const auto                        n{a_.comp_.nominal_of(owner)};
        std::vector<stdx::option<memory>> out;
        if (!n) { return out; }
        for (const auto& term : regions_.field_terms(*n, index)) {
            out.emplace_back(term.what == kind::SELF     ? stdx::option<memory>{memory::OWNED}
                             : term.what == kind::STATIC ? stdx::option<memory>{memory::STATIC}
                                                         : stdx::none);
        }
        return out;
    }

    // What reading memory that the value at `p` owns borrows
    [[nodiscard]] auto holder_loans(const lent_place& p, u32 slot, std::string_view field)
        -> loan_set {
        if (p.raw) { return {}; }
        auto out{address_loans(p, slot)};
        auto held{p};
        for (auto& base : held.bases) { base.path.emplace_back(field); }
        add_loans(out, contents_loan(held, now_, OWN_PARTS | slot, true));
        return out;
    }

    // The same, but for the loan of what it holds
    [[nodiscard]] auto address_loans(const lent_place& p, u32 slot) -> loan_set {
        if (p.through) { return p.via.empty() ? loan_set{} : p.via.back(); }
        // A by-value `self` has given the value to the function, which may take it apart
        const auto root{p.bases.front().root};
        if (mod_.tag_of(root) == tag::param) {
            auto rec{a_.record(root)};
            rec.skip_str().skip_body().skip_body();
            if ((rec.u32_field() & flags::PARAM_SELF) != 0) { return {}; }
        }
        return lend(p, now_, OWN_PARTS | slot);
    }

    // Lends what the value at `p` holds, as the `part`th thing `at` lends
    [[nodiscard]] auto contents_loan(const lent_place& p, inst_id at, u32 part, bool exact)
        -> loan_set {
        if (p.raw) { return {}; }
        std::vector<place_base> places;
        for (const auto& base : p.bases) {
            // Somewhere unknown in a value is no place to tell apart from others in it
            const bool known{!base.within || std::ranges::any_of(base.path, is_picked)};
            if (known) { places.emplace_back(base); }
        }
        if (places.empty()) { return {}; }
        // How deep it lies tells apart the owners that one instruction goes through
        const auto depth{static_cast<u32>(p.bases.front().path.size() & 0xFFFU) << 16U};
        const auto key{(u64{std::to_underlying(at)} << 32U) | CONTENTS | depth | part};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            loans_.emplace_back<loan>({.made     = at,
                                       .of       = places.front(),
                                       .through  = true,
                                       .contents = true,
                                       .places   = std::move(places),
                                       .exact    = exact});
        } else {
            // A later turn of a loop may reach it under more names
            auto& all{loans_[known->second].places};
            for (auto& place : places) {
                if (!std::ranges::contains(all, place)) { all.emplace_back(std::move(place)); }
            }
        }
        for (const auto& borrow : p.via) { add_loans(loans_[known->second].reached_by, borrow); }
        renew(known->second);
        return {known->second};
    }

    // Ends every borrow of what the value at `p` holds, but for those it lives by itself
    auto invalidate(inst_id           at,
                    const lent_place& changed,
                    ending_kind       why,
                    bool              writes  = true,
                    const loan_set&   own     = {},
                    bool              handles = true) -> void {
        if (changed.raw || !may_own(*changed.type)) { return; }
        // Memory leads back to its allocator, which nothing done to what lies there changes
        const auto sources{sources_of(changed)};
        auto       p{changed};
        std::erase_if(p.bases, [&](const place_base& base) {
            return std::ranges::any_of(sources, [&](u32 id) {
                return loans_[id].of.root == base.root && loans_[id].of.path == base.path;
            });
        });
        if (p.bases.empty()) { p.bases = changed.bases; }
        auto mine{all_of(loans_at(p))};
        for (const auto& borrow : p.via) { add_loans(mine, borrow); }
        add_loans(mine, own);
        // A struct may hold an arena and what is made on it, which goes with the arena's memory
        std::erase_if(mine, [&](u32 id) {
            return loans_[id].allocated &&
                   std::ranges::any_of(loans_[id].places, [&](const place_base& place) {
                       return std::ranges::any_of(p.bases, [&](const place_base& base) {
                           return !base.within && base.root == place.root &&
                                  lies_in(place.path, base.path);
                       });
                   });
        });
        const auto                        end_contents{[&](gsl::span<const place_base> bases) {
            for (const auto& base : bases) {
                if (mod_.tag_of(base.root) == tag::capture) {
                    if (const auto slot{captured_slot(base)}) {
                        note_once(own_borrows_.ended,
                                  std::pair{mod_.data_of(base.root).un.aux, *slot});
                    }
                } else if (const auto global{a_.mutable_globals_.find(base.root)};
                           global != a_.mutable_globals_.end()) {
                    note_once(own_borrows_.globals, global->second);
                }
                if (!base.path.empty()) {
                    note_held(own_borrows_.changed,
                              base.root,
                              base.path.front(),
                              at,
                              borrow_named(bases, base.root));
                    note_change(base.root, base.path.front());
                }
            }
            for (const auto& base : bases) {
                const auto part{part_of_lent(base)};
                if (part && base.path.front() == THROUGH) { outpace(*part); }
            }
            end_contents_of(at, bases, why, mine);
            end_behind_slot(at, bases, why, mine);
        }};
        ankerl::unordered_dense::set<u32> seen;
        end_contents(p.bases);
        if (!writes) { return check_marked(at, p, why); }
        // So is what it can write through the borrows it was made with, as a writer's buffer is
        std::vector<lent_place> pending{p};
        while (!pending.empty()) {
            const auto from{std::move(pending.back())};
            pending.pop_back();
            for (const auto id : written_through(from, handles)) {
                const bool source{std::ranges::binary_search(sources, id)};
                if (loans_[id].contents || source || !loans_[id].type || !seen.insert(id).second) {
                    continue;
                }
                pending.emplace_back(
                    lent_place{.type = loans_[id].type.get(), .bases = {loans_[id].of}});
                end_contents(pending.back().bases);
            }
        }
        check_marked(at, p, why);
    }

    // The loans of the allocators that memory reached on the way to `p` was taken from
    [[nodiscard]] auto sources_of(const lent_place& p) const -> loan_set {
        loan_set out;
        for (const auto& borrow : p.via) {
            for (const auto id : borrow) { add_loans(out, loans_[id].sources); }
        }
        return out;
    }

    // The field of a parameter that the one borrow on the way to what is at `bases` is in
    [[nodiscard]] static auto borrow_named(gsl::span<const place_base> bases, inst_id root)
        -> stdx::option<place_path> {
        for (const auto& base : bases) {
            if (base.root != root || base.path.empty() || base.path.front() != THROUGH) {
                continue;
            }
            const auto rest{base.path | std::views::drop(1)};
            const auto end{std::ranges::find(rest, THROUGH)};
            place_path field{rest.begin(), end};
            const bool one{end != rest.end() &&
                           std::ranges::find(end + 1, rest.end(), THROUGH) == rest.end()};
            if (one && is_named_path(field)) { return field; }
        }
        return stdx::none;
    }

    // Notes that this body uses, at `at`, a borrow that a parameter was given holding
    auto note_held(std::vector<body_borrows::held>& all,
                   inst_id                          root,
                   std::string_view                 step,
                   inst_id                          at,
                   const stdx::option<place_path>&  field = stdx::none) -> void {
        const auto param{params_.find(root)};
        if (param == params_.end() || !is_behind_slot(step)) { return; }
        const auto  index{static_cast<u32>(param->second)};
        const auto  slot{slot_behind(step)};
        const auto& slots{sig_->params[index].slots};
        if (slot >= slots.size() || slots[slot].what == comp::region_slot::kind::ORIGIN) { return; }
        const bool known{std::ranges::any_of(all, [&](const body_borrows::held& one) {
            return one.param == index && one.slot == slot && (!one.field || one.field == field);
        })};
        if (!known) {
            all.emplace_back<body_borrows::held>(
                {.param = index, .slot = slot, .at = at, .field = field});
        }
    }

    // The loans the value at `p` holds to write by, and those a handle only says it holds
    [[nodiscard]] auto written_through(const lent_place& p, bool handles = true) -> loan_set {
        return written_by(*p.type, loans_at(p), handles);
    }

    // The same for a value of type `of` that holds `held`
    [[nodiscard]] auto written_by(const types::type& of, const slot_loans& held, bool handles)
        -> loan_set {
        loan_set                          out;
        gsl::not_null<const types::type*> type{&of};
        while (const auto array{type->get_data().as_opt<types::array>()}) {
            type = &array->underlying;
        }
        // What an erased value holds isn't known, so each may be written by
        if (type->get_kind() == types::type_kind::DYN) {
            for (const auto id : all_of(held)) {
                const bool may{loans_[id].writable || loans_[id].region};
                if (may && !loans_[id].contents) { add_loans(out, {id}); }
            }
            return out;
        }
        const auto n{a_.comp_.nominal_of(*type)};
        const auto slots{regions_.slots_of(*type)};
        const auto terms{n ? regions_.own_terms(*n) : std::vector<comp::region_term>{}};
        for (usize i{0}; i < held.size() && i < slots.size(); ++i) {
            const bool named{i < terms.size() &&
                             terms[i].what == comp::region_term::kind::DECLARED};
            const bool given{(slots[i].what == comp::region_slot::kind::BORROW ||
                              slots[i].what == comp::region_slot::kind::DECLARED) &&
                             slots[i].writes};
            const bool writes{!named || slots[i].writes || (handles && slots[i].is_phantom)};
            if ((!named && !given) || !writes) { continue; }
            for (const auto id : held[i]) {
                const auto& lent{loans_[id]};
                // What lies behind the borrow comes along, and isn't what the slot writes
                const bool other{!handles && lent.type &&
                                 !regions_.refers_to(*type, static_cast<u32>(i), *lent.type)};
                if (lent.writable && !other) { add_loans(out, {id}); }
            }
        }
        return out;
    }

    // Ends what a parameter's borrow led to, where no field tells it from others in the same slot
    auto end_behind_slot(inst_id                     at,
                         gsl::span<const place_base> bases,
                         ending_kind                 why,
                         const loan_set&             mine) -> void {
        for (const auto& base : bases) {
            const bool only{base.path.size() == 1 && is_behind_slot(base.path.front()) &&
                            std::ranges::count(bases, base.root, &place_base::root) == 1};
            if (!only || !params_.contains(base.root)) { continue; }
            end_loans({why, at}, [&](const loan& l) {
                const auto id{static_cast<u32>(&l - loans_.data())};
                return l.contents && !std::ranges::binary_search(mine, id) &&
                       std::ranges::any_of(l.reached_by, [&](u32 by) {
                           const auto& of{loans_[by].of};
                           return of.root == base.root && of.path == base.path;
                       });
            });
        }
    }

    auto end_contents_of(inst_id                     at,
                         gsl::span<const place_base> bases,
                         ending_kind                 why,
                         const loan_set&             mine) -> void {
        end_loans({why, at}, [&](const loan& l) {
            const auto id{static_cast<u32>(&l - loans_.data())};
            return l.contents && !std::ranges::binary_search(mine, id) &&
                   std::ranges::any_of(l.places, [&](const place_base& place) {
                       return std::ranges::any_of(bases, [&](const place_base& base) {
                           const bool known{!base.within ||
                                            std::ranges::any_of(base.path, is_picked)};
                           if (!known || base.root != place.root) { return false; }
                           return lies_in(place.path, base.path) ||
                                  (!l.exact && lies_in(base.path, place.path));
                       });
                   });
        });
    }

    // A function that ends borrows of what its own argument holds has to say so
    auto check_marked(inst_id at, const lent_place& p, ending_kind why) -> void {
        if (!sig_) { return; }
        // An impl for many types can't say it of only some, so its callers go by its body
        const bool for_many{a_.fn_ && is_impl_for_many(*a_.fn_)};
        for (const auto& base : p.bases) {
            const auto param{params_.find(base.root)};
            if (base.foreign || base.path.empty() || param == params_.end()) { continue; }
            const auto& given{sig_->params[param->second]};
            // One written through `&` has no way to say so
            const bool lent{!given.type ||
                            (!given.type->is_constant() &&
                             (given.type->get_kind() == types::type_kind::REFERENCE ||
                              given.type->get_kind() == types::type_kind::SLICE))};
            if (!lent || given.ends_contents) { continue; }
            // An interface's caller knows of this effect only for its receiver
            if (for_many && a_.fn_->self_modifier && param->second == 0) {
                note_once(own_borrows_.unmarked, static_cast<u32>(param->second));
                continue;
            }
            if (!unmarked_.insert(base.root).second) { continue; }
            const auto name{a_.record(base.root).str_field()};
            a_.comp_.report_borrow(
                a_.u_,
                mod_.src_of(at),
                sema::error::UNMARKED_INVALIDATES,
                fmt::format(
                    "This {} what `{}` holds, which ends what a caller borrowed from inside "
                    "it, and the signature doesn't say so; mark {} `@[invalidates]`",
                    why == ending_kind::OVERWRITTEN ? "drops" : "may move or release",
                    name,
                    marks_method(base.root) ? "the method" : "the parameter"),
                {},
                marking_fixes(base.root));
        }
    }

    // Whether `fn` meets its interface for more types than one, each by an instance of its own
    [[nodiscard]] static auto is_impl_for_many(const instance& fn) -> bool {
        return fn.impl && fn.impl->interface && !fn.impl->params.empty();
    }

    // Whether the signature leaves open which of its arguments a type from around it borrows from
    [[nodiscard]] static auto says_little(const instance& fn, const comp::signature_regions& sig)
        -> bool {
        if (is_impl_for_many(fn)) { return true; }
        for (usize s{0}; s < sig.result_terms.size() && s < sig.result.size(); ++s) {
            const auto& term{sig.result_terms[s]};
            if (term.what == comp::region_term::kind::HELD && term.outer &&
                sig.result[s].size() > 1) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] auto marks_method(inst_id param) const -> bool {
        auto rec{a_.record(param)};
        rec.skip_str().skip_body().skip_body();
        return (rec.u32_field() & flags::PARAM_SELF) != 0;
    }

    // The fix writing `@[invalidates]` on `param`, or before the `fn` of the method it is `self` of
    [[nodiscard]] auto marking_fixes(inst_id param) const -> std::vector<diagnostic_fix> {
        const bool method{marks_method(param)};
        const auto node{mod_.src_of(method ? a_.fn_->func : param).as_opt<ast::node_id>()};
        if (!node) { return {}; }
        const auto at{a_.u_.source->ast.location_of(*node)};
        return {{.title = method ? std::string{"Mark the method `@[invalidates]`"}
                                 : fmt::format("Mark `{}` `@[invalidates]`",
                                               a_.record(param).str_field()),
                 .edits = {{.span        = {at, at},
                            .replacement = "@[invalidates] ",
                            .file        = a_.u_.source->path}}}};
    }

    // The step to the element at `index`, which says which one when that is known
    [[nodiscard]] auto element_step(stdx::option<ref> index) const -> std::string_view {
        const auto inst{index ? as_inst(*index) : stdx::none};
        const auto value{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (value == a_.values_.end()) { return ELEMENT; }
        const auto known{a_.comptime_value(value->second)};
        if (!known) { return ELEMENT; }
        const auto at{int_of(a_.comp_.constants(), *known)};
        return at ? a_.comp_.lasting_name(fmt::format("[{}]", at->to_string())) : ELEMENT;
    }

    [[nodiscard]] auto element_of(lent_place p, stdx::option<ref> index = stdx::none)
        -> stdx::option<lent_place> {
        const auto step{element_step(index)};
        if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
        const auto& data{p.type->get_data()};
        if (const auto array{data.as_opt<types::array>()}) {
            for (auto& base : p.bases) { base.path.emplace_back(step); }
            p.type = &array->underlying;
            return p;
        }
        // A tuple's element is its field of that number
        if (const auto tuple{data.as_opt<types::struct_t>()}; tuple && is_element(step)) {
            const auto name{step.substr(1, step.size() - 2)};
            return field_of(std::move(p), name);
        }
        if (const auto slice{data.as_opt<types::slice>()}) {
            enter_borrow(p, slice->underlying, step);
            return p;
        }
        // A pointer's elements, or a type indexed some other way
        if (p.type->get_kind() == types::type_kind::POINTER) {
            deref(p);
            return p;
        }
        return stdx::none;
    }

    // Where `r` is, or for a temporary the value itself, none for what holds nothing
    [[nodiscard]] auto place_of(ref r) -> stdx::option<lent_place> {
        auto       inst{as_inst(r)};
        const auto type{type_of(r)};
        if (!inst || !type) { return stdx::none; }
        switch (mod_.tag_of(*inst)) {
        case tag::capture:
            // Each mention of a capture is the same one
            inst = captures_.try_emplace(mod_.data_of(*inst).un.aux, *inst).first->second;
            break;
        case tag::field_ptr:
        case tag::field_val: {
            auto       rec{a_.record(*inst)};
            const auto object{*rec.ref_field()};
            const auto name{rec.str_field()};
            if (auto base{place_of(object)}) {
                if (auto field{field_of(std::move(*base), name)}) { return field; }
            }
            break;
        }
        case tag::elem_ptr: {
            auto       rec{a_.record(*inst)};
            const auto indexed{*rec.ref_field()};
            const auto index{rec.ref_field()};
            if (auto base{viewed_place(*inst, place_of(indexed))}) {
                if (auto element{element_of(std::move(*base), index)}) { return element; }
            }
            break;
        }
        case tag::elem_val:
            // Once read through a `view`, an item is a value like any other
            if (a_.viewed_.contains(*inst) && made_.contains(*inst)) { break; }
            if (auto base{viewed_place(*inst, place_of(mod_.data_of(*inst).bin.lhs))}) {
                if (auto element{element_of(std::move(*base), mod_.data_of(*inst).bin.rhs)}) {
                    return element;
                }
            }
            break;
        case tag::deref:
            if (auto base{place_of(mod_.data_of(*inst).un.operand)}) {
                deref(*base);
                return base;
            }
            break;
        case tag::load: return place_of(mod_.data_of(*inst).un.operand);
        default:        break;
        }
        // Each mention of a mutable global is the same one
        if (const auto global{a_.mutable_globals_.find(*inst)};
            global != a_.mutable_globals_.end()) {
            inst = globals_.try_emplace(global->second, *inst).first->second;
        }
        std::vector<stdx::option<u32>> slots;
        for (u32 i{0}; i < slot_count(*type); ++i) { slots.emplace_back(i); }
        return lent_place{.type  = type.get(),
                          .bases = {{.root = *inst, .slots = std::move(slots)}}};
    }

    // What `root` holds, to be written to, none for a temporary
    [[nodiscard]] auto held_mut(inst_id root) -> stdx::option<slot_loans&> {
        if (const auto found{state_.held.find(root)}; found != state_.held.end()) {
            return found->second;
        }
        // A capture is written over what it was captured holding
        if (mod_.tag_of(root) == tag::capture) {
            const auto captured{receive_capture(root)};
            if (!captured) { return stdx::none; }
            return state_.held.emplace(root, slot_loans{*captured}).first->second;
        }
        const auto type{mod_.tag_of(root) == tag::param ? type_of(inst_ref(root))
                                                        : stdx::option<const types::type&>{}};
        if (!type) { return stdx::none; }
        return state_.held.emplace(root, slot_loans(slot_count(*type))).first->second;
    }

    [[nodiscard]] auto held_by(inst_id root) -> stdx::option<const slot_loans&> {
        if (const auto found{state_.held.find(root)}; found != state_.held.end()) {
            return found->second;
        }
        if (mod_.tag_of(root) == tag::capture) { return receive_capture(root); }
        if (const auto found{made_.find(root)}; found != made_.end()) { return found->second; }
        return stdx::none;
    }

    // Whether a borrow is one to write through, where what isn't a borrow may hold such a one
    [[nodiscard]] static auto may_write(const types::type& type) -> bool {
        const auto kind{type.get_kind()};
        return (kind != types::type_kind::REFERENCE && kind != types::type_kind::SLICE) ||
               !type.is_constant();
    }

    // Whether `root` outlives the body, as what a closure captured and a global do
    [[nodiscard]] auto is_outer(inst_id root) const -> bool {
        return mod_.tag_of(root) == tag::capture || a_.mutable_globals_.contains(root);
    }

    // Whether `root` has a name to show, which a temporary doesn't
    [[nodiscard]] auto is_named(inst_id root) const -> bool {
        return is_local(mod_.tag_of(root)) || is_outer(root);
    }

    // What a capture that is a borrow refers to lives further out, and is told apart by a loan
    auto receive_capture(inst_id root) -> stdx::option<const slot_loans&> {
        const auto type{type_of(inst_ref(root))};
        if (!type) { return stdx::none; }
        const auto slots{regions_.slots_of(*type)};
        slot_loans held;
        for (u32 s{0}; s < slots.size(); ++s) {
            const auto key{(u64{std::to_underlying(root)} << 32U) | s};
            const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
            if (fresh) {
                std::vector<stdx::option<u32>> reached;
                for (u32 k{0}; k < slots[s].reaches; ++k) { reached.emplace_back(s + 1 + k); }
                const auto parts{regions_.parts_holding(*type, s)};
                const auto behind{s > 0 ? a_.comp_.lasting_name(fmt::format("'{}", s)) : THROUGH};
                loans_.emplace_back<loan>(
                    {.made     = root,
                     .of       = {.root = root, .path = {behind}, .slots = std::move(reached)},
                     .through  = true,
                     .writable = may_write(*parts.back().first),
                     .type     = types::pointee_of(*parts.back().first)});
            }
            held.emplace_back(loan_set{known->second});
        }
        return made_.insert_or_assign(root, std::move(held)).first->second;
    }

    // Those of `held`, which a local holds in `slot`, that may be in the part of it at `base`
    [[nodiscard]] auto held_in(const place_base& base, u32 slot, loan_set held) const -> loan_set {
        const auto all{state_.placed.find(base.root)};
        if (all == state_.placed.end() || base.within) { return held; }
        std::erase_if(held, [&](u32 id) {
            bool placed{false};
            for (const auto& one : all->second) {
                if (one.slot != slot || one.id != id) { continue; }
                if (overlaps(one.field, base.path)) { return false; }
                placed = true;
            }
            return placed;
        });
        return held;
    }

    // Has `slot` of `base` hold `loans` as well, in the field that `base` is if it is one
    auto add_held(const place_base& base, u32 slot, const loan_set& loans) -> void {
        const auto held{held_mut(base.root)};
        if (!held || slot >= held->size()) { return; }
        // One at an index that isn't known is somewhere in the array
        const auto       named{named_steps(base.path)};
        const bool       known{!base.within && named > 0 &&
                               (named == base.path.size() || base.path[named] == ELEMENT)};
        const place_path at{base.path.begin(), base.path.begin() + static_cast<isize>(named)};
        for (const auto id : loans) {
            const bool there{std::ranges::binary_search((*held)[slot], id)};
            if (!known) {
                unplace(base.root, slot, id);
            } else if (!there || is_placed(state_, base.root, slot, id)) {
                place_loan(state_, base.root, {.slot = slot, .id = id, .field = at});
            }
        }
        add_loans((*held)[slot], loans);
    }

    // Has `id` be just anywhere in `local`, as far as anything tells
    auto unplace(inst_id local, u32 slot, u32 id) -> void {
        const auto all{state_.placed.find(local)};
        if (all == state_.placed.end()) { return; }
        std::erase_if(all->second,
                      [&](const auto& one) { return one.slot == slot && one.id == id; });
        if (all->second.empty()) { state_.placed.erase(local); }
    }

    // Has `local` hold `now` in the places it held `was`
    static auto exchange_placed(path_state& state, inst_id local, u32 was, u32 now) -> void {
        const auto all{state.placed.find(local)};
        if (all == state.placed.end()) { return; }
        for (auto& one : all->second) {
            if (one.id == was) { one.id = now; }
        }
        std::ranges::sort(all->second);
    }

    // Takes from `local` what it held in the field at `path` alone
    auto empty_field(inst_id local, const place_path& path) -> void {
        const auto all{state_.placed.find(local)};
        const auto held{state_.held.find(local)};
        if (all == state_.placed.end() || held == state_.held.end()) { return; }
        std::vector<std::pair<u32, u32>> taken;
        std::erase_if(all->second, [&](const placed_loan& one) {
            if (!covers(path, one.field)) { return false; }
            taken.emplace_back(one.slot, one.id);
            return true;
        });
        if (all->second.empty()) { state_.placed.erase(local); }
        for (const auto& [slot, id] : taken) {
            if (slot < held->second.size() && !is_placed(state_, local, slot, id)) {
                std::erase(held->second[slot], id);
            }
        }
    }

    // Whether `base` is where `p` is whatever happens, not one of several places
    [[nodiscard]] static auto is_exact(const lent_place& p, const place_base& base) -> bool {
        return !p.raw && !p.payload && !base.within &&
               (base.path.empty() || is_named_path(base.path)) &&
               std::ranges::all_of(p.via, [](const loan_set& by) { return by.size() == 1; });
    }
    // Whether `base` is only another name of a place in the same local that `p` names by its fields
    [[nodiscard]] static auto is_renamed(const lent_place& p, const place_base& base) -> bool {
        return !base.path.empty() && is_behind_slot(base.path.front()) &&
               std::ranges::any_of(p.bases, [&](const place_base& other) {
                   return other.root == base.root && is_named_path(other.path);
               });
    }

    // Borrows in a value, each with the field of the value it is in
    using located = std::vector<std::pair<u32, place_path>>;

    // Those of the value at `p` that are known to be in some field of it
    [[nodiscard]] auto parts_at(const lent_place& p) -> located {
        located  out;
        loan_set loose;
        for (const auto& base : p.bases) {
            if (p.raw || base.within) { return {}; }
            const auto held{held_by(base.root)};
            if (!held || is_renamed(p, base)) { continue; }
            for (const auto slot : base.slots) {
                if (!slot || *slot >= held->size()) { continue; }
                for (const auto id : held_in(base, *slot, (*held)[*slot])) {
                    if (!is_placed(state_, base.root, *slot, id)) { add_loans(loose, {id}); }
                }
            }
            const auto all{state_.placed.find(base.root)};
            if (all == state_.placed.end()) { continue; }
            for (const auto& one : all->second) {
                if (covers(base.path, one.field)) {
                    note_once(out, std::pair{one.id, past(one.field, base.path.size())});
                } else if (covers(one.field, base.path)) {
                    add_loans(loose, {one.id});
                }
            }
        }
        std::erase_if(out, [&](const auto& one) {
            return std::ranges::binary_search(loose, one.first) || one.second.empty();
        });
        return out;
    }

    // The same for what `r` gives, before it is stored anywhere
    [[nodiscard]] auto parts_in(ref r) -> located {
        const auto inst{as_inst(r)};
        if (!inst) { return {}; }
        const auto under{[](std::string_view step, located inner) {
            for (auto& [id, path] : inner) { path.insert(path.begin(), step); }
            return inner;
        }};
        // What a value in a field holds is in that field, wherever in it that may be
        const auto within{[&](std::string_view name, ref value) {
            auto inner{parts_in(value)};
            for (const auto id : all_of(loans_of(value))) {
                if (std::ranges::none_of(inner, [&](const auto& one) { return one.first == id; })) {
                    inner.emplace_back(id, place_path{});
                }
            }
            return under(name, std::move(inner));
        }};
        switch (mod_.tag_of(*inst)) {
        case tag::load:
        case tag::move: {
            const auto p{place_of(mod_.data_of(*inst).un.operand)};
            return p ? parts_at(*p) : located{};
        }
        case tag::ref_of: {
            const auto p{place_of(*a_.record(*inst).ref_field())};
            return p ? under(THROUGH, parts_at(*p)) : located{};
        }
        case tag::init_struct: {
            located                                out;
            ankerl::unordered_dense::map<u32, u32> times;
            for (const auto& [name, value] : analysis::fields_given(mod_, *inst)) {
                for (const auto id : all_of(loans_of(value))) { ++times[id]; }
                std::ranges::move(within(a_.comp_.lasting_name(name), value),
                                  std::back_inserter(out));
            }
            std::erase_if(out, [&](const auto& one) { return times[one.first] != 1; });
            return out;
        }
        case tag::unwrap: {
            const auto from{*a_.record(*inst).ref_field()};
            const auto type{type_of(from)};
            auto       inner{parts_in(from)};
            if (!type || type->get_kind() != types::type_kind::UNION) { return {}; }
            for (auto& [id, path] : inner) { path.erase(path.begin()); }
            std::erase_if(inner, [](const auto& one) { return one.second.empty(); });
            return inner;
        }
        case tag::call: {
            auto       rec{a_.record(*inst)};
            const auto callee{as_inst(*rec.ref_field())};
            if (!callee || mod_.tag_of(*callee) != tag::implicit_access ||
                a_.callees_.contains(*inst)) {
                break;
            }
            rec.skip_ref();
            const auto args{rec.refs_field()};
            if (args.size() != 1) { return {}; }
            return within(mod_.string(mod_.data_of(*callee).str), args.front());
        }
        default: break;
        }
        if (const auto p{place_of(r)}) { return parts_at(*p); }
        // What a call gives has no place until it is stored somewhere
        located    out;
        const auto given{state_.placed.find(*inst)};
        for (const auto& one :
             given == state_.placed.end() ? std::vector<placed_loan>{} : given->second) {
            note_once(out, std::pair{one.id, one.field});
        }
        return out;
    }

    // Tells which field of `p`, which was just given what `parts` tells of, each borrow is in
    auto place_parts(const lent_place& p, const located& parts) -> void {
        loan_set ids;
        for (const auto& [id, path] : parts) { add_loans(ids, {id}); }
        for (const auto& base : p.bases) {
            const auto held{held_by(base.root)};
            if (!held || !is_exact(p, base) || is_renamed(p, base)) { continue; }
            for (u32 slot{0}; slot < held->size(); ++slot) {
                for (const auto id : ids) {
                    if (!std::ranges::binary_search((*held)[slot], id)) { continue; }
                    if (!base.path.empty() && !unplace_at(base, slot, id)) { continue; }
                    for (const auto& [of, path] : parts) {
                        auto field{joined(base.path, path)};
                        if (of != id || !is_named_path(field)) { continue; }
                        place_loan(
                            state_, base.root, {.slot = slot, .id = id, .field = std::move(field)});
                    }
                }
            }
        }
    }
    // Forgets that `id` is somewhere in the field `base` is, if that is known
    auto unplace_at(const place_base& base, u32 slot, u32 id) -> bool {
        const auto all{state_.placed.find(base.root)};
        return all != state_.placed.end() &&
               std::erase_if(all->second, [&](const placed_loan& one) {
                   return one.slot == slot && one.id == id && one.field == base.path;
               }) != 0;
    }

    // `held` at `base`, marked as old where it is data that a parameter was given holding
    [[nodiscard]] auto as_first_held(const place_base& base, const types::type& type, loan_set held)
        -> loan_set {
        const auto param{lent_by(base)};
        const auto view{type.get_data().as_opt<types::slice>()};
        const auto to{view ? stdx::option<const types::type&>{view->underlying}
                           : stdx::option<const types::type&>{types::pointee_of(type)}};
        const auto since{param ? state_.changed.find({*param, ENTRY}) : state_.changed.end()};
        if (since == state_.changed.end() || !to || base.path.size() < 2 ||
            std::ranges::count(base.path, THROUGH) != 1 || may_own(*to) ||
            is_refilled(since->second, past(base.path, 1))) {
            return held;
        }
        // One read after a change that didn't refill it is old already
        const bool stale{std::ranges::any_of(state_.changed, [&](const auto& entry) {
            return entry.first.first == *param && entry.first.second != ENTRY &&
                   !is_refilled(entry.second, past(base.path, 1));
        })};
        auto&      twins{stale ? old_twins_ : first_twins_};
        loan_set   out;
        for (const auto id : held) {
            const auto& of{loans_[id].of};
            const bool  given{loans_[id].region && of.root == base.root && !of.path.empty() &&
                              is_behind_slot(of.path.front())};
            if (!given || old_.contains(id) || first_.contains(id)) {
                add_loans(out, {id});
                continue;
            }
            const auto next{static_cast<u32>(loans_.size())};
            u32        twin{next};
            if (loans_[id].origin) {
                // Memory that the value owns is one thing per field, which are freed one by one
                const auto field{past(base.path, 1)};
                if (std::ranges::any_of(state_.rewritten, [&](const auto& one) {
                        return one.first == *param && covers(one.second, field);
                    })) {
                    add_loans(out, {id});
                    continue;
                }
                const auto known{std::ranges::find_if(owned_twins_, [&](const owned_twin& one) {
                    return one.of == id && one.stale == stale && one.field == field;
                })};
                if (known != owned_twins_.end()) {
                    twin = known->twin;
                } else {
                    owned_twins_.emplace_back<owned_twin>({id, stale, field, twin});
                }
            } else {
                twin = twins.try_emplace(id, next).first->second;
            }
            if (twin == next) {
                auto copy{loans_[id]};
                loans_.emplace_back(std::move(copy));
                twin_of_.try_emplace(twin, stands_for(id));
                (stale ? old_ : first_).insert(twin);
            }
            if (!stale && !is_held(twin)) { std::erase(state_.aged, twin); }
            add_loans(out, {twin});
        }
        return out;
    }
    [[nodiscard]] auto is_held(u32 id) const -> bool {
        return std::ranges::any_of(state_.held,
                                   [&](const auto& local) { return holds(local.second, id); });
    }
    // Whether storing `id` leaves what `root` was given holding there, as `any` of it may
    [[nodiscard]] auto is_first_held(u32 id, inst_id root, bool any) const -> bool {
        const auto& of{loans_[id].of};
        return loans_[id].region && of.root == root && !of.path.empty() &&
               is_behind_slot(of.path.front()) &&
               (any || old_.contains(id) || std::ranges::binary_search(state_.aged, id));
    }

    // The loans each slot of the value at `p` may carry
    [[nodiscard]] auto loans_at(const lent_place& p) -> slot_loans {
        slot_loans out(slot_count(*p.type));
        for (usize i{0}; i < out.size() && i < p.owned.size(); ++i) {
            if (p.owned[i]) { out[i] = p.owned[i]->loans; }
        }
        for (const auto& base : p.bases) {
            const auto held{held_by(base.root)};
            if (!held) { continue; }
            for (usize i{0}; i < out.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (slot && *slot < held->size()) {
                    add_loans(out[i],
                              as_first_held(base, *p.type, held_in(base, *slot, (*held)[*slot])));
                }
            }
        }
        add_shared(*p.type, out);
        return out;
    }

    [[nodiscard]] auto loans_of(ref r) -> slot_loans {
        if (const auto inst{as_inst(r)}) {
            if (const auto found{made_.find(*inst)}; found != made_.end()) { return found->second; }
        }
        const auto p{place_of(r)};
        return p ? loans_at(*p) : slot_loans{};
    }

    // Lends `p` at `at`, as the `part`th place it does, and lends again a borrow `p` goes through
    [[nodiscard]] auto lend(const lent_place& p, inst_id at, u32 part) -> loan_set {
        if (p.raw) { return {}; }
        loan_set out;
        if (p.through) { out = p.via.back(); }
        const auto& own{p.bases.front()};
        // A part of what a borrow reaches is lent as that part
        const bool narrow{own.path.size() > 1 ||
                          (!own.path.empty() && is_element(own.path.back()))};
        if (p.through && !p.payload && narrow) {
            for (const auto id : p.via.back()) {
                if (!loans_[id].contents || loans_[id].piece) {
                    add_loans(out, {narrowed(p, at, part, id)});
                }
            }
            return out;
        }
        const bool captured{is_outer(own.root)};
        if ((!captured && !ends(own.root) && !is_made_here(own.root)) ||
            (p.through && !p.payload)) {
            return out;
        }
        const auto key{(u64{std::to_underlying(at)} << 32U) | part};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            loans_.emplace_back<loan>({.made    = at,
                                       .of      = own,
                                       .through = p.through || captured,
                                       .payload = p.payload,
                                       .type    = *p.type,
                                       .owned   = p.owned});
        }
        remake(known->second);
        add_loans(out, {known->second});
        return out;
    }

    // The loan of a copy that the call `at` made of what `root` is, to lend that instead
    [[nodiscard]] auto lend_copy(inst_id at, inst_id root) -> loan_set {
        const auto id{lend_temporary(at, root)};
        copies_.insert(root);
        return id;
    }

    // Lends the value that `root` made, which nothing names
    [[nodiscard]] auto lend_temporary(inst_id at, inst_id root) -> loan_set {
        const auto key{(u64{std::to_underlying(at)} << 32U) | TEMPORARY};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) { loans_.emplace_back<loan>({.made = at, .of = {.root = root}}); }
        remake(known->second);
        return {known->second};
    }

    // Whether `r` is known at compile time, as a literal of what is all known is
    [[nodiscard]] auto is_known(ref r) const -> bool {
        const auto inst{as_inst(r)};
        if (!inst) { return true; }
        const auto value{a_.values_.find(*inst)};
        if (value != a_.values_.end()) {
            const auto& held{value->second};
            if (held.template is<function_ref>() || held.template is<generic_ref>() ||
                a_.comptime_value(held)) {
                return true;
            }
        }
        switch (mod_.tag_of(*inst)) {
        case tag::ref_of:      return is_known(*a_.record(*inst).ref_field());
        case tag::init_struct:
        case tag::init_array:
        case tag::array_lit:
            return std::ranges::all_of(analysis::fields_given(mod_, *inst),
                                       [&](const auto& field) { return is_known(field.second); });
        default: return false;
        }
    }

    // Whether `root` is a value made in the function's own frame that nothing names
    [[nodiscard]] auto is_made_here(inst_id root) const -> bool {
        if (at_comptime_) { return false; }
        if (copies_.contains(root)) { return true; }
        const auto t{mod_.tag_of(root)};
        switch (t) {
        case tag::call:
        case tag::field_call:
        case tag::closure:
        case tag::init_struct:
        case tag::init_array:
        case tag::array_lit:
        case tag::with_init:
        case tag::unwrap:      break;
        default:
            // An operator's result
            if (t < tag::add || t > tag::bit_not) { return false; }
        }
        // One known at compile time is stored with the program
        const auto value{a_.values_.find(root)};
        if (value == a_.values_.end() || a_.comptime_value(value->second)) { return false; }
        // So is what `&.{ 1, 2 }` slices, whose type comes from where it goes
        const auto type{type_of(inst_ref(root))};
        return type ? !types::pointee_of(*type) : !is_known(inst_ref(root));
    }

    // A temporary made again goes where the one of an earlier turn was
    auto remake(u32 id) -> void {
        const bool made_here{!loans_[id].through && is_made_here(loans_[id].of.root)};
        if (made_here && std::ranges::any_of(state_.held, [&](const auto& local) {
                return holds(local.second, id);
            })) {
            state_.ended.try_emplace(id, ending{ending_kind::REMADE, loans_[id].of.root});
        }
        renew(id);
    }
    [[nodiscard]] static auto holds(const slot_loans& slots, u32 id) -> bool {
        return std::ranges::any_of(
            slots, [&](const loan_set& slot) { return std::ranges::binary_search(slot, id); });
    }

    // Made again in a loop's next turn, a loan is a new one, and what still holds it an older one
    auto renew(u32 id) -> void {
        const auto                           ended{state_.ended.find(id)};
        const bool                           crossed{std::erase(state_.crossed, id) != 0};
        auto                                 passed{std::ranges::equal_range(
            state_.outpaced, id, {}, [](const auto& one) { return one.first; })};
        std::vector<body_borrows::lent_part> outpaced;
        for (const auto& [of, by] : passed) { outpaced.emplace_back(by); }
        state_.outpaced.erase(passed.begin(), passed.end());
        if (ended == state_.ended.end() && !crossed && outpaced.empty()) { return; }
        const auto how{ended == state_.ended.end() ? stdx::option<ending>{}
                                                   : stdx::option<ending>{ended->second}};
        if (how) { state_.ended.erase(ended); }
        stdx::option<u32> older;
        for (auto& [local, slots] : state_.held) {
            for (auto& slot : slots) {
                if (!std::ranges::binary_search(slot, id)) { continue; }
                if (!older) { older = older_loan(id); }
                std::erase(slot, id);
                add_loans(slot, {*older});
            }
            if (older) { exchange_placed(state_, local, id, *older); }
        }
        if (older && how) { state_.ended.insert_or_assign(*older, *how); }
        if (older && crossed) { add_loans(state_.crossed, {*older}); }
        // What a capture was given in that turn is the older one too
        const auto keeps{[&](const auto& one) { return one.second == id; }};
        if (std::ranges::any_of(state_.stored, keeps)) {
            if (!older) {
                older = older_loan(id);
                if (how) { state_.ended.insert_or_assign(*older, *how); }
            }
            const auto before{state_.stored};
            std::erase_if(state_.stored, keeps);
            for (const auto& [slot, of] : before) {
                if (of == id) { insert_sorted(state_.stored, std::pair{slot, *older}); }
            }
        }
        for (const auto& by : outpaced) {
            if (older) { note_outpaced(*older, by); }
        }
    }

    [[nodiscard]] auto older_loan(u32 id) -> u32 {
        const auto [known, fresh]{older_.try_emplace(id, static_cast<u32>(loans_.size()))};
        if (fresh) {
            auto copy{loans_[id]};
            loans_.emplace_back(std::move(copy));
        }
        return known->second;
    }

    // Where paths meet: what each says, the values it gave, and what of them is still laid out
    struct meeting {
        path_state&      state;
        slot_loans*      value{nullptr};
        gsl::span<shape> shapes{};
        loan_set         given{};
    };
    // Tells a borrow that some path ended from the same one held only where no path did
    auto keep_apart(gsl::span<meeting> paths) -> void {
        loan_set gone;
        for (const auto& path : paths) {
            for (const auto& [id, how] : path.state.ended) { add_loans(gone, {id}); }
        }
        std::erase_if(gone, [&](u32 id) {
            return twin_of_.contains(id) || std::ranges::all_of(paths, [&](const meeting& path) {
                       return path.state.ended.contains(id);
                   });
        });
        if (gone.empty()) { return; }
        for (auto& path : paths) {
            if (path.value) { path.given = all_of(*path.value); }
            for (const auto& given : path.shapes) { add_loans(path.given, all_within(given)); }
        }
        for (auto& path : paths) {
            const auto& state{path.state};
            for (const auto id : gone) {
                if (state.ended.contains(id) || state.lent.contains(id) ||
                    state.kept.contains(id) || state.running.contains(id)) {
                    continue;
                }
                const auto known{twins_.find(id)};
                const bool taken{known != twins_.end() &&
                                 std::ranges::any_of(paths, [&](const meeting& other) {
                                     return other.state.ended.contains(known->second);
                                 })};
                if (!taken) { rename_in(path, paths, id); }
            }
        }
    }
    // Has `path` hold the twin of `id` wherever no path that ended it holds it too
    auto rename_in(meeting& path, gsl::span<const meeting> paths, u32 id) -> void {
        const auto only_here{[&](const auto& holds) {
            return std::ranges::none_of(paths, [&](const meeting& other) {
                return other.state.ended.contains(id) && holds(other);
            });
        }};
        const auto holds_id{
            [&](const loan_set& loans) { return std::ranges::binary_search(loans, id); }};
        for (auto& [local, slots] : path.state.held) {
            for (usize s{0}; s < slots.size(); ++s) {
                if (!holds_id(slots[s])) { continue; }
                const bool apart{only_here([&](const meeting& other) {
                    const auto theirs{other.state.held.find(local)};
                    return theirs != other.state.held.end() && s < theirs->second.size() &&
                           holds_id(theirs->second[s]);
                })};
                if (apart) {
                    rename(slots[s], id);
                    if (const auto twin{twins_.find(id)}; twin != twins_.end()) {
                        exchange_placed(path.state, local, id, twin->second);
                        if (std::ranges::binary_search(path.state.crossed, id)) {
                            add_loans(path.state.crossed, {twin->second});
                        }
                    }
                }
            }
        }
        if (!holds_id(path.given) ||
            !only_here([&](const meeting& other) { return holds_id(other.given); })) {
            return;
        }
        if (path.value) {
            for (auto& slot : *path.value) { rename(slot, id); }
        }
        for (auto& given : path.shapes) { rename(given, id); }
    }
    auto rename(loan_set& loans, u32 id) -> void {
        if (std::erase(loans, id) == 0) { return; }
        const auto [known, fresh]{twins_.try_emplace(id, static_cast<u32>(loans_.size()))};
        if (fresh) {
            auto copy{loans_[id]};
            loans_.emplace_back(std::move(copy));
            twin_of_.try_emplace(known->second, id);
        }
        add_loans(loans, {known->second});
    }
    auto rename(shape& given, u32 id) -> void {
        for (auto& slot : given.loans) { rename(slot, id); }
        for (auto& [name, value] : given.fields) { rename(value, id); }
        for (auto& path : given.either) { rename(path, id); }
    }
    // The loan that `id` is the twin of, or itself
    [[nodiscard]] auto stands_for(u32 id) const -> u32 {
        const auto of{twin_of_.find(id)};
        return of == twin_of_.end() ? id : of->second;
    }
    // Goes on from either of two paths
    [[nodiscard]] auto merge(flow_state a, flow_state b) -> flow_state {
        if (a && b) {
            settle(a);
            settle(b);
            std::array paths{meeting{*a}, meeting{*b}};
            keep_apart(paths);
        }
        return join(std::move(a), b);
    }

    // The part of the loan `whole` that `p`, reached through it, is
    [[nodiscard]] auto narrowed(const lent_place& p, inst_id at, u32 part, u32 whole) -> u32 {
        const auto key{
            std::pair{(u64{std::to_underlying(at)} << 32U) | part, (u64{whole} << 2U) | 2U}};
        const auto [known, fresh]{part_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            loans_.emplace_back<loan>({.made    = at,
                                       .of      = p.bases.front(),
                                       .through = true,
                                       .type    = *p.type,
                                       .owned   = p.owned,
                                       .places  = other_names(p),
                                       .part_of = whole});
        }
        return known->second;
    }

    // The names under which `p` lies in something viewed or in a parameter, beside its first
    [[nodiscard]] auto other_names(const lent_place& p) const -> std::vector<place_base> {
        std::vector<place_base> out;
        for (const auto& base : p.bases | std::views::drop(1)) {
            const bool given{params_.contains(base.root) && !base.within};
            if (given || std::ranges::contains(base.path, VIEWED)) { out.emplace_back(base); }
        }
        return out;
    }

    // Whether `root` goes away while the function runs, as a local does and a kept temporary
    [[nodiscard]] auto ends(inst_id root) const -> bool {
        return is_local(mod_.tag_of(root)) || a_.temps_.contains(root);
    }

    auto end_loans(ending how, const auto& which) -> void {
        for (u32 id{0}; id < loans_.size(); ++id) {
            if (!which(loans_[id])) { continue; }
            const auto [was, fresh]{state_.ended.try_emplace(id, how)};
            if (!fresh && was->second.unless && !how.unless) { was->second = how; }
        }
        if (how.why == ending_kind::SCOPE) { return; }
        for (const auto& [id, keepers] : state_.kept) {
            if (!state_.ended.contains(id)) { continue; }
            for (const auto& keeper : keepers) {
                if (!keeper.by || !state_.ended.contains(*keeper.by)) { report_kept(id, keeper); }
            }
        }
    }

    // Where in the open bodies `local` is declared, none for one that is a temporary's
    [[nodiscard]] auto declared_at(inst_id local) const -> stdx::option<std::pair<usize, usize>> {
        if (params_.contains(local)) { return std::pair{0UZ, 0UZ}; }
        for (usize depth{open_.size()}; depth > 0; --depth) {
            const auto& body{open_[depth - 1]};
            const auto  at{std::ranges::find(body, local)};
            if (at != body.end()) {
                return std::pair{depth, static_cast<usize>(at - body.begin())};
            }
        }
        return stdx::none;
    }

    // Whether what `lent` lends is still there when what `by` lends goes
    [[nodiscard]] auto lasts_as_long(const loan& lent, const loan& by) const -> bool {
        if (lent.region) {
            if (by.region) { return is_kept(*lent.region, *by.region); }
            // What a closure captured is there for longer than one of its calls
            return !is_outer(by.of.root) || may_be_static(*lent.region);
        }
        // What isn't this body's own is its maker's to say
        if (lent.through) { return true; }
        if (by.region || by.through) { return false; }
        const auto mine{declared_at(lent.of.root)};
        const auto theirs{declared_at(by.of.root)};
        return mine && theirs && *mine <= *theirs;
    }

    // Whether the signature asks that what `longer` borrows stays as long as what `shorter` does
    [[nodiscard]] auto is_kept(u32 longer, u32 shorter) const -> bool {
        if (may_be_static(longer)) { return true; }
        // One that a single argument has is of one thing, however it was reached
        if (longer == shorter) {
            usize held{0};
            for (const auto& param : sig_->params) {
                held += static_cast<usize>(std::ranges::count(param.regions, longer));
            }
            return held == 1;
        }
        // What a borrow reaches is there for as long as the borrow
        for (const auto& param : sig_->params) {
            for (usize s{0}; s < param.slots.size(); ++s) {
                if (param.regions[s] != shorter) { continue; }
                const auto inside{gsl::span{param.regions}.subspan(s + 1, param.slots[s].reaches)};
                if (std::ranges::contains(inside, longer)) { return true; }
            }
        }
        std::vector<u32> reached{longer};
        for (usize i{0}; i < reached.size(); ++i) {
            // What a function given gives goes where the values of its type do
            for (const auto to : sig_->outlives[reached[i]]) {
                const bool data{sig_->regions[to].what == comp::region_term::kind::HELD};
                if (data && !std::ranges::contains(reached, to)) { reached.emplace_back(to); }
            }
            for (const auto& [from, to] : sig_->kept) {
                if (from != reached[i] || std::ranges::contains(reached, to)) { continue; }
                if (to == shorter) { return true; }
                reached.emplace_back(to);
            }
        }
        return false;
    }

    // How a signature asks that what `lent` borrows stays as long as what `by` lends
    [[nodiscard]] auto asked(const loan& lent, stdx::option<u32> by) const -> std::string {
        if (!lent.region) { return {}; }
        const auto longer{name_of(sig_->regions[*lent.region])};
        const auto region{by ? loans_[*by].region : stdx::none};
        const auto shorter{region ? name_of(sig_->regions[*region]) : std::string_view{}};
        const bool named{!longer.empty() && !shorter.empty()};
        return fmt::format("; name both regions and ask the caller for it, as in `where '{}: '{}`",
                           named ? longer : "a",
                           named ? shorter : "b");
    }

    auto report_kept(u32 id, const keeping& how) -> void {
        if (!reported_.insert(id).second) { return; }
        const auto&                  lent{loans_[id]};
        const auto                   shown{[&](const loan& of) {
            const auto named{std::ranges::find_if(
                of.places, [&](const place_base& place) { return is_named(place.root); })};
            const auto root{named != of.places.end() ? named->root : of.of.root};
            return is_named(root) ? fmt::format("`{}`", name_at(root)) : std::string{"a temporary"};
        }};
        const auto                   keeper{[&] {
            if (!how.by) { return std::string{"the program"}; }
            const auto& by{loans_[*how.by]};
            return by.region ? fmt::format("what {} borrows", shown(by)) : shown(by);
        }()};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(lent.made), fmt::format("{} is borrowed here", shown(lent))));
        if (const auto gone{state_.ended.find(id)}; gone != state_.ended.end()) {
            notes.emplace_back(
                a_.comp_.located_note(a_.u_, mod_.src_of(gone->second.at), "and it ends here"));
        }
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(how.at),
            lent.region ? sema::error::UNDECLARED_OUTLIVES : sema::error::BORROW_OUTLIVED,
            fmt::format("This keeps a borrow of {} for as long as {} lasts, and {} may end first{}",
                        shown(lent),
                        keeper,
                        shown(lent),
                        asked(lent, how.by)),
            std::move(notes));
    }

    // Ends the locals `body` declares, and what was lent of them
    auto end_scope(gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            if (!is_local(mod_.tag_of(inst))) { continue; }
            end_loans({ending_kind::SCOPE, inst},
                      [&](const loan& l) { return !l.through && l.of.root == inst; });
        }
        // A local that is gone holds nothing
        for (const auto inst : body) {
            state_.held.erase(inst);
            state_.placed.erase(inst);
            state_.verdicts.erase(inst);
        }
    }

    // What `from` carries, laid out for a type with `count` slots
    [[nodiscard]] static auto adapt(slot_loans from, usize count) -> slot_loans {
        if (from.size() == count) { return from; }
        slot_loans out;
        out.assign(count, all_of(from));
        return out;
    }

    // Whether `type` owns a value known as a `dyn` alone, as a `Box(dyn I)` does
    [[nodiscard]] auto owns_erased(const types::type& type) -> bool {
        const auto n{type.get_kind() == types::type_kind::STRUCT ? a_.comp_.nominal_of(type)
                                                                 : stdx::none};
        const auto held{n ? regions_.type_arguments(*n)
                          : std::vector<gsl::not_null<const types::type*>>{}};
        if (held.empty()) { return false; }
        const auto callable{held.front()->get_data().as_opt<types::function>()};
        return held.front()->get_kind() == types::type_kind::DYN || (callable && callable->erased);
    }

    // What an owner of a `from` carries once it is `type`, which knows its value as a `dyn` alone
    [[nodiscard]] auto adapt_erased(const slot_loans&  given,
                                    const types::type& from,
                                    const types::type& type) -> slot_loans {
        const auto had{regions_.slots_of(from)};
        const auto has{regions_.slots_of(type)};
        if (had.size() != given.size()) { return adapt_to(given, type); }
        slot_loans out(has.size());
        // Where memory came from is still that, whichever part of the value it is for
        const auto source{[](const comp::region_slot& slot) {
            return slot.what == comp::region_slot::kind::ORIGIN;
        }};
        for (usize i{0}; i < given.size(); ++i) {
            for (usize s{0}; s < out.size(); ++s) {
                if (source(had[i]) == source(has[s])) { add_loans(out[s], given[i]); }
            }
        }
        return out;
    }

    // The same for `type`, whose trait object holds all that the value it was made of did
    [[nodiscard]] auto adapt_to(slot_loans from, const types::type& type) -> slot_loans {
        const auto borrow{type.get_data().as_opt<types::reference>()};
        const auto count{slot_count(type)};
        const bool object{borrow && borrow->underlying.get_kind() == types::type_kind::DYN};
        if (!object || from.empty() || from.size() == count) {
            return adapt(std::move(from), count);
        }
        slot_loans out(count);
        for (usize i{1}; i < from.size(); ++i) { add_loans(out.back(), from[i]); }
        out.front() = std::move(from.front());
        return out;
    }

    // Writes `loans` where `p` is, in place of what was there when that is known to be all of it
    auto write(const lent_place& p, const slot_loans& loans) -> void {
        const bool elements{std::ranges::any_of(p.bases, [](const place_base& base) {
            return std::ranges::any_of(base.path, is_element);
        })};
        const bool whole{!p.through && !p.raw && !elements};
        for (const auto& base : p.bases) {
            const auto held{held_mut(base.root)};
            if (!held || is_renamed(p, base)) { continue; }
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (!slot || *slot >= held->size()) { continue; }
                // Another field may share the slot, unless the local is all there is to it
                if (whole && base.path.empty()) {
                    (*held)[*slot] = loans[i];
                } else {
                    add_held(base, *slot, loans[i]);
                }
            }
        }
    }

    // Notes that `to` of what `param` lends was given `value`, from the fields that is read from
    auto note_shuffled(u32 owner, ref value, const place_path& to) -> void {
        std::vector<place_path> from;
        const auto              at{read_from(value)};
        for (const auto& base : at ? at->bases : std::vector<place_base>{}) {
            auto of{at->raw || is_renamed(*at, base) ? stdx::none : owner_of(base)};
            if (!of || of->first != owner) {
                from.clear();
                break;
            }
            from.emplace_back(std::move(of->second));
        }
        if (from.empty()) { from.emplace_back(); }
        for (auto& field : from) {
            if (field == to) { continue; }
            note_once(own_borrows_.shuffled,
                      body_borrows::shuffling{.param = owner, .from = std::move(field), .to = to});
        }
    }
    // The parameter or the capture that `base` is a field of, and which one
    [[nodiscard]] auto owner_of(const place_base& base) const
        -> stdx::option<std::pair<u32, place_path>> {
        if (const auto param{lent_by(base)}) { return std::pair{*param, past(base.path, 1)}; }
        if (mod_.tag_of(base.root) != tag::capture || base.within || !is_named_path(base.path)) {
            return stdx::none;
        }
        const auto slot{mod_.data_of(base.root).un.aux};
        return std::pair{body_borrows::shuffling::CAPTURED | slot,
                         past(base.path, base.path.front() == THROUGH ? 1 : 0)};
    }
    // Whether any of `loans` is of what the capture that `base` is in holds
    [[nodiscard]] auto from_same_capture(const place_base& base, const loan_set& loans) const
        -> bool {
        return mod_.tag_of(base.root) == tag::capture && std::ranges::any_of(loans, [&](u32 id) {
                   return capture_of(loans_[id]) == mod_.data_of(base.root).un.aux;
               });
    }
    // The place that `value` is all or some of what lies in, if it is read from one alone
    [[nodiscard]] auto read_from(ref value) -> stdx::option<lent_place> {
        const auto inst{as_inst(value)};
        if (!inst) { return stdx::none; }
        switch (mod_.tag_of(*inst)) {
        case tag::load:
        case tag::move:  return place_of(mod_.data_of(*inst).un.operand);
        case tag::slice: {
            // One of an array borrows it instead
            auto p{place_of(*a_.record(*inst).ref_field())};
            if (!p || p->type->get_kind() != types::type_kind::SLICE) { return stdx::none; }
            return p;
        }
        default: return place_of(value);
        }
    }

    // Has `loans`, in the fields that `parts` tells, be all that is at `p` from here on
    auto replace_at(const lent_place& p, const slot_loans& loans, const located& parts, ref value)
        -> void {
        const auto made{as_inst(value)};
        const bool is_literal{made && mod_.tag_of(*made) == tag::init_struct};
        for (const auto& base : p.bases) {
            if (!is_exact(p, base) || is_renamed(p, base)) { continue; }
            if (base.path.empty()) {
                state_.placed.erase(base.root);
                continue;
            }
            empty_field(base.root, base.path);
            if (from_same_capture(base, all_of(loans))) {
                const auto own{owner_of(base)};
                if (own) { note_shuffled(own->first, value, own->second); }
            }
            const auto param{lent_by(base)};
            if (!param) { continue; }
            const auto      field{past(base.path, 1)};
            const std::pair written{*param, field};
            const auto      place{std::ranges::lower_bound(state_.rewritten, written)};
            if (place == state_.rewritten.end() || *place != written) {
                state_.rewritten.insert(place, written);
            }
            // What was there before the memory changed is no newer for being stored again
            std::vector<std::string_view> old;
            bool                          anywhere{false};
            for (const auto id : all_of(loans)) {
                if (!is_first_held(id,
                                   base.root,
                                   !is_literal && p.type->get_kind() == types::type_kind::STRUCT)) {
                    continue;
                }
                bool known{false};
                for (const auto& [of, path] : parts) {
                    if (of != id) { continue; }
                    note_once(old, path.front());
                    known = true;
                }
                anywhere = anywhere || !known;
            }
            if (old.empty() && !anywhere) {
                note_refilled(base, {.field = {}});
                // What another field was given holding is as new as it was there
                const bool given{std::ranges::any_of(all_of(loans), [&](u32 id) {
                    return first_.contains(id) && loans_[id].of.root == base.root;
                })};
                if (given) {
                    std::erase_if(state_.changed[{*param, ENTRY}], [&](const refill& one) {
                        return covers(one.field, field) || covers(field, one.field);
                    });
                    note_shuffled(*param, value, field);
                }
                continue;
            }
            for (auto& [key, fields] : state_.changed) {
                if (key.first != *param) { continue; }
                std::erase_if(fields, [&](const refill& one) {
                    return covers(one.field, field) || covers(field, one.field);
                });
            }
            const auto st{p.type->get_data().as_opt<types::struct_t>()};
            if (anywhere || !st) {
                note_shuffled(*param, value, field);
                continue;
            }
            for (const auto name : st->field_names) {
                if (std::ranges::contains(old, name)) {
                    note_once(own_borrows_.shuffled,
                              body_borrows::shuffling{
                                  .param = *param, .from = {}, .to = joined(field, {name})});
                } else {
                    note_refilled(base, {.field = {name}});
                }
            }
        }
    }

    // The parameter that `base` lies in what it lends, by nothing but fields
    [[nodiscard]] auto lent_by(const place_base& base) const -> stdx::option<u32> {
        const auto param{params_.find(base.root)};
        if (param == params_.end() || base.within || base.path.empty() ||
            base.path.front() != THROUGH || !is_named_path(base.path)) {
            return stdx::none;
        }
        return static_cast<u32>(param->second);
    }

    // Notes that `how.field` of what is at `base` holds nothing from before any change
    auto note_refilled(const place_base& base, const refill& how) -> void {
        const auto param{lent_by(base)};
        if (!param) { return; }
        auto one{how};
        one.field.insert(one.field.begin(), base.path.begin() + 1, base.path.end());
        for (auto& [key, fields] : state_.changed) {
            if (key.first == *param) { add_refill(fields, one); }
        }
    }
    static auto add_refill(std::vector<refill>& fields, const refill& one) -> void {
        if (std::ranges::any_of(fields, [&](const refill& known) {
                return !known.on && covers(known.field, one.field);
            })) {
            return;
        }
        fields.emplace_back(one);
        fields = in_both(fields, fields);
    }
    [[nodiscard]] static auto is_refilled(gsl::span<const refill> fields, const place_path& field)
        -> bool {
        return std::ranges::any_of(
            fields, [&](const refill& one) { return !one.on && covers(one.field, field); });
    }

    // Notes that what `root` leads to by the step `by` changed
    auto note_change(inst_id root, std::string_view by) -> void {
        const auto param{params_.find(root)};
        if (param == params_.end() || !is_behind_slot(by)) { return; }
        const auto index{static_cast<u32>(param->second)};
        state_.changed[{index, slot_behind(by)}].clear();
        outpace({.param = index, .slot = slot_behind(by)});
        if (const auto since{state_.changed.find({index, ENTRY})}; since != state_.changed.end()) {
            since->second.clear();
        }
        for (const auto id : first_) {
            if (loans_[id].of.root == root) { add_loans(state_.aged, {id}); }
        }
    }

    // Notes that the borrow in the field `p` is gone through, whose memory may be gone by now
    auto note_read(const lent_place& p) -> void {
        if (!sig_ || p.bases.empty() || p.bases.front().slots.empty()) { return; }
        const auto& base{p.bases.front()};
        const auto  param{lent_by(base)};
        const auto  field{past(base.path, 1)};
        const auto& at{base.slots.front()};
        if (!param || field.empty() || !at) { return; }
        note_read(*param, at, field);
    }
    auto note_read(u32 param, stdx::option<u32> slot, const place_path& field) -> void {
        const auto since{state_.changed.find({param, ENTRY})};
        if (since == state_.changed.end() || is_refilled(since->second, field)) { return; }
        note_once(own_borrows_.reads, {.param = param, .slot = {}, .field = field});
        for (const auto& [key, fields] : state_.changed) {
            if (key.first != param || key.second == ENTRY || (slot && *slot != key.second) ||
                is_refilled(fields, field)) {
                continue;
            }
            note_once(own_borrows_.reads, {.param = param, .slot = key.second, .field = field});
        }
    }

    // Notes, on a way out that `says` this of the result, which fields were refilled by then
    auto note_refills(const verdict& says) -> void {
        const auto happened{[&](usize how, u32 on) {
            const auto other{on ^ 1U};
            return std::ranges::binary_search(says.rules_out[how], other) ||
                   !std::ranges::binary_search(state_.open, other);
        }};
        for (const auto& [into, id] : state_.stored) {
            if (!state_.ended.contains(id)) { continue; }
            for (auto& one : own_borrows_.moved) {
                one.stale = one.stale || (one.behind && one.into == into);
            }
        }
        for (const auto& [root, all] : state_.placed) {
            for (const auto& one : all) {
                const auto param{lent_by({.root = root, .path = one.field})};
                if (param && loans_[one.id].contents && state_.ended.contains(one.id)) {
                    note_once(own_borrows_.stale,
                              body_borrows::lent_field{*param, past(one.field, 1)});
                }
            }
        }
        for (const auto& [key, fields] : state_.changed) {
            for (usize how{0}; how < says.never.size(); ++how) {
                if (says.never[how]) { continue; }
                std::vector<refill> here;
                for (const auto& one : fields) {
                    if (!one.on || happened(how, *one.on)) { here.emplace_back(refill{one.field}); }
                }
                const auto slot{key.second == ENTRY ? stdx::option<u32>{}
                                                    : stdx::option<u32>{key.second}};
                const auto known{std::ranges::find_if(own_borrows_.refilled, [&](const auto& one) {
                    return one.param == key.first && one.slot == slot &&
                           one.on_success == (how == 1);
                })};
                if (known != own_borrows_.refilled.end()) {
                    std::vector<refill> before;
                    for (auto& field : known->fields) { before.emplace_back(refill{field}); }
                    here = in_both(before, here);
                }
                std::vector<place_path> out;
                out.reserve(here.size());
                for (auto& one : here) { out.emplace_back(std::move(one.field)); }
                if (known != own_borrows_.refilled.end()) {
                    known->fields = std::move(out);
                } else {
                    own_borrows_.refilled.emplace_back<body_borrows::refilling>(
                        {key.first, slot, how == 1, std::move(out)});
                }
            }
        }
    }

    auto use(inst_id at, const loan_set& loans) -> void {
        for (const auto id : loans) {
            if (std::ranges::binary_search(state_.crossed, id)) {
                note_leading({id}, stdx::none, body_borrows::leading::IN_FRAME);
                own_borrows_.cancels_with_held = own_borrows_.cancels_with_held || cancelling_;
            }
            note_crossings(id);
            const auto ended{state_.ended.find(id)};
            if (ended != state_.ended.end()) {
                report(id, at, ended->second);
            } else if (loans_[id].allocated && !state_.ended.empty()) {
                if (const auto source{ended_source(id)}) {
                    report(*source, at, state_.ended.find(*source)->second);
                }
            }
        }
    }
    // Notes that what `id` lies in may have been changed by another parameter's borrow by now
    auto note_crossings(u32 id) -> void {
        const auto changes{std::ranges::equal_range(
            state_.outpaced, id, {}, [](const auto& one) { return one.first; })};
        if (changes.empty()) { return; }
        for (const auto& from : lent_from(id)) {
            for (const auto& [of, by] : changes) {
                if (from.param != by.param || from.slot != by.slot) {
                    note_once(own_borrows_.crossings,
                              body_borrows::crossing{.read = from, .changed = by});
                }
            }
        }
    }
    // The parameters' borrows that lead to what `id` lies in, by the slot of each
    [[nodiscard]] auto lent_from(u32 id) const -> std::vector<body_borrows::lent_part> {
        std::vector<body_borrows::lent_part> out;
        const auto                           add{[&](const place_base& at) {
            const auto part{part_of_lent(at)};
            if (part && !std::ranges::contains(out, *part)) { out.emplace_back(*part); }
        }};
        if (!loans_[id].contents) { return out; }
        for (const auto& place : loans_[id].places) { add(place); }
        for (const auto by : loans_[id].reached_by) {
            // One named by its field already isn't somewhere in all that the borrow leads to
            const auto part{part_of_lent(loans_[by].of)};
            const bool named{part && std::ranges::any_of(out, [&](const auto& one) {
                                 return one.param == part->param && one.slot == part->slot;
                             })};
            if (!named) { add(loans_[by].of); }
        }
        return out;
    }
    // Which part of what a parameter's borrow leads to `at` is in, none past another borrow
    [[nodiscard]] auto part_of_lent(const place_base& at) const
        -> stdx::option<body_borrows::lent_part> {
        const auto param{params_.find(at.root)};
        if (!sig_ || param == params_.end() || at.path.empty()) { return stdx::none; }
        const auto& step{at.path.front()};
        if (step != THROUGH && !is_behind_slot(step)) { return stdx::none; }
        if (step == THROUGH && std::ranges::count(at.path, THROUGH) != 1) { return stdx::none; }
        const auto  slot{slot_behind(step)};
        const auto& slots{sig_->params[param->second].slots};
        // Memory leads back to its allocator, which nothing done to what lies there changes
        if (slot >= slots.size() || slots[slot].allocates ||
            slots[slot].what == comp::region_slot::kind::ORIGIN) {
            return stdx::none;
        }
        const auto rest{at.path | std::views::drop(1)};
        return body_borrows::lent_part{
            .param = static_cast<u32>(param->second),
            .slot  = slot,
            .field = {rest.begin(), std::ranges::find_if_not(rest, [](std::string_view step) {
                          return is_field(step) && !is_picked(step);
                      })}};
    }
    // Notes that what the borrow `by` of a parameter leads to changed, for all still borrowed
    auto outpace(const body_borrows::lent_part& by) -> void {
        for (const auto& [local, slots] : state_.held) {
            for (const auto id : all_of(slots)) {
                if (loans_[id].contents) { note_outpaced(id, by); }
            }
        }
    }
    auto note_outpaced(u32 id, const body_borrows::lent_part& by) -> void {
        const std::pair one{id, by};
        const auto      at{std::ranges::lower_bound(state_.outpaced, one)};
        if (at == state_.outpaced.end() || *at != one) { state_.outpaced.insert(at, one); }
    }

    // Memory that ended and that the allocator behind `id` was made of, as an arena on an arena is
    [[nodiscard]] auto ended_source(u32 id) -> stdx::option<u32> {
        std::vector<u32>                  pending{id};
        ankerl::unordered_dense::set<u32> seen{id};
        while (!pending.empty()) {
            const auto from{loans_[pending.back()].places};
            pending.pop_back();
            for (const auto& place : from) {
                const auto held{state_.held.find(place.root)};
                const auto type{type_of(inst_ref(place.root))};
                if (held == state_.held.end() || !type || !is_local(mod_.tag_of(place.root))) {
                    continue;
                }
                const auto slots{regions_.slots_of(*type)};
                for (usize s{0}; s < slots.size() && s < held->second.size(); ++s) {
                    if (slots[s].what != comp::region_slot::kind::ORIGIN) { continue; }
                    for (const auto source : held->second[s]) {
                        if (!loans_[source].allocated || !seen.insert(source).second) { continue; }
                        if (state_.ended.contains(source)) { return source; }
                        pending.emplace_back(source);
                    }
                }
            }
        }
        return stdx::none;
    }
    auto use(inst_id at, const slot_loans& loans) -> void {
        for (const auto& slot : loans) { use(at, slot); }
    }
    // Going through a borrow uses it, whatever is then done with what it reaches
    auto use_way(inst_id at, const lent_place& p) -> void {
        for (const auto& borrow : p.via) { use(at, borrow); }
    }
    // A slice's length lies beside its pointer, so one behind a borrow is read through it
    auto read_length(inst_id inst) -> void {
        auto       rec{a_.record(inst)};
        const auto object{*rec.ref_field()};
        const auto type{type_of(object)};
        if (rec.str_field() != "len" || !type || type->get_kind() != types::type_kind::REFERENCE) {
            return;
        }
        auto p{place_of(object)};
        while (p && p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
        if (!p || p->type->get_kind() != types::type_kind::SLICE) { return; }
        use_way(inst, *p);
        touch(inst, *p, false);
    }
    // Whether what is lent by `lent` may be reached at one of `bases`
    [[nodiscard]] auto meets(const loan& lent, gsl::span<const place_base> bases) -> bool {
        return std::ranges::any_of(bases, [&](const place_base& base) {
            const auto shared{[&](const place_base& place) {
                if (place.root != base.root) { return false; }
                const auto shorter{std::min(place.path.size(), base.path.size())};
                for (usize i{0}; i < shorter; ++i) {
                    if (is_picked(place.path[i]) || is_picked(base.path[i])) {
                        return may_be_picked(place.path, base.path, i);
                    }
                    if (!may_meet(place.path[i], base.path[i])) { return false; }
                }
                return overlaps(place.path, base.path);
            }};
            if (lent.piece) { return shared(*lent.piece); }
            return lent.contents ? std::ranges::any_of(lent.places, shared) : shared(lent.of);
        });
    }

    // Reads or writes the place at `bases`, which another thread may be using
    auto touch(inst_id at, gsl::span<const place_base> bases, bool writes) -> void {
        if (state_.lent.empty()) { return; }
        for (const auto& [id, how] : state_.lent) {
            if ((!how.may_write && !writes) || std::ranges::binary_search(lent_now_, id)) {
                continue;
            }
            if (meets(loans_[id], bases)) { return report_lent(id, at, how); }
        }
    }
    auto touch(inst_id at, const lent_place& p, bool writes) -> void {
        if (!p.raw) { touch(at, p.bases, writes); }
    }

    auto use_value(inst_id at, ref r) -> slot_loans {
        auto loans{loans_of(r)};
        use(at, loans);
        return loans;
    }

    [[nodiscard]] auto walk(gsl::span<const inst_id> body, flow_state in) -> walked {
        if (!in) { return {}; }
        state_ = std::move(*in);
        open_.emplace_back(body);
        const auto close{gsl::finally([&] { open_.pop_back(); })};
        const auto waiting{waiting_.size()};
        const auto forget{gsl::finally([&] { waiting_.resize(waiting); })};
        for (usize i{0}; i < body.size(); ++i) {
            const auto inst{body[i]};
            const auto t{mod_.tag_of(inst)};
            if (t == tag::str) { continue; }
            if (t == tag::yield) {
                const auto given{mod_.data_of(inst).un.operand};
                auto       yielded{loans_of(given)};
                auto       shapes{std::vector{shape_of(given)}};
                auto       says{verdict_of(given)};
                end_scope(body);
                return {.state   = std::move(state_),
                        .yielded = std::move(yielded),
                        .shapes  = std::move(shapes),
                        .says    = std::move(says)};
            }
            if (is_nested(t)) { continue; }
            // Sema stops at what nothing reaches, such as code after a call that never returns
            if (!a_.values_.contains(inst)) { return {}; }
            next_ = i + 1 < body.size() ? stdx::option<inst_id>{body[i + 1]} : stdx::none;
            if (const auto call{a_.receiver_reads_.find(inst)}; call != a_.receiver_reads_.end()) {
                for (const auto made : call->second) { read_receiver(made); }
            }
            use_waiting(inst);
            if (!step(inst, t) || a_.path_ends_.contains(inst)) { return {}; }
            judge(inst, t);
            use_waiting(inst, true);
            wait_for_use(inst, t);
        }
        end_scope(body);
        return {.state = std::move(state_)};
    }

    // Gives `inst` the loans it carries, laid out for its own type
    auto make(inst_id inst, slot_loans loans) -> void {
        const auto type{type_of(inst_ref(inst))};
        // What gets its type from where it goes is laid out there
        made_.insert_or_assign(inst, type ? adapt_to(std::move(loans), *type) : loans);
    }
    auto hold(inst_id local, slot_loans loans) -> void {
        const auto type{type_of(inst_ref(local))};
        if (!type) { return; }
        state_.held.insert_or_assign(local, adapt_to(std::move(loans), *type));
        state_.placed.erase(local);
    }

    // Whether anything goes on after `inst`
    [[nodiscard]] auto step(inst_id inst, tag t) -> bool {
        check_started(inst, t);
        const bool goes_on{step_borrows(inst, t)};
        // A loop starts what it walks at each turn
        if (t != tag::for_iter) { note_started(inst, t); }
        return goes_on;
    }

    // Reports a generator or future that is moved where it may have started
    auto check_started(inst_id inst, tag t) -> void {
        if (at_comptime_ || state_.started.empty()) { return; }
        const auto check{[&](ref moved) {
            const auto type{type_of(moved)};
            const auto what{type ? starts_->held_in(*type) : std::string_view{}};
            const auto from{what.empty() ? stdx::none : starts_->place_of(moved)};
            if (!from) { return; }
            for (const auto& at : starts_->resolve(*from, state_.aims)) {
                const auto begun{std::ranges::find_if(
                    state_.started, [&](const auto& one) { return one.of.meets(at); })};
                if (begun == state_.started.end()) { continue; }
                return report_started(inst, at, what, begun->at);
            }
        }};
        // A method that takes `self` by value takes all of what it is called on
        if (const auto how{a_.receiver_uses_.find(inst)}; t == tag::field_call &&
                                                          how != a_.receiver_uses_.end() &&
                                                          how->second == modifier::VALUE) {
            const auto object{*a_.record(inst).ref_field()};
            if (!names_type(object)) { check(object); }
        }
        if (t == tag::move) {
            // One that has finished may be let go of from anywhere
            if (!starts_->lets_go(inst)) { check(mod_.data_of(inst).un.operand); }
            return;
        }
        if (t != tag::closure) { return; }
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto captured{*rec.ref_field()};
            const bool lent{(rec.u32_field() & flags::CAPTURE_BY_REF) != 0};
            rec.skip_str();
            if (!lent) { check(captured); }
        }
    }

    auto report_started(inst_id                        at,
                        const started_frames::held_at& moved,
                        std::string_view               what,
                        inst_id                        begun) -> void {
        if (!reported_moves_.insert(at).second) { return; }
        const auto  root{mod_.tag_of(moved.root) == tag::alloc_mut ||
                                 mod_.tag_of(moved.root) == tag::let_value ||
                                 mod_.tag_of(moved.root) == tag::param
                             ? a_.record(moved.root).str_field()
                             : std::string_view{}};
        const auto& src{mod_.src_of(at)};
        const auto  name{root.empty() ? std::string{"this"} : fmt::format("`{}`", root)};
        auto        note{a_.comp_.located_note(
            a_.u_, mod_.src_of(begun), fmt::format("the {} may start here", what))};
        DISCARD(a_.comp_.report(
            a_.u_,
            src,
            sema::error::STARTED_FRAME_MOVED,
            fmt::format(
                "{} is moved after the {} it holds may have started, which would leave what "
                "that borrows of itself behind; {}",
                name,
                what,
                starts_->is_dropped(at) && !root.empty()
                    ? fmt::format("drop it where it is with `_ = {}`", root)
                    : "move it before, lend it with `&mut`, or put it in a `std.Box` first, which "
                      "can be moved at any time"),
            std::move(note)));
    }

    // Keeps track of which generators and futures have started
    auto note_started(inst_id inst, tag t) -> void {
        if (at_comptime_) { return; }
        switch (t) {
        // A local declared again holds one that hasn't
        case tag::let_value: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            forget_started({.root = inst});
            if (const auto init{rec.ref_field()}) { put_frame({.root = inst}, *init); }
            return;
        }
        case tag::alloc_mut: return forget_started({.root = inst});
        case tag::store:     return replace_frame(inst);
        case tag::move:      {
            const auto from{starts_->place_of(mod_.data_of(inst).un.operand)};
            const auto type{type_of(mod_.data_of(inst).un.operand)};
            if (!from || !type || starts_->held_in(*type).empty()) { return; }
            // Handed to something else, a future may run there
            if (!starts_->is_bound(inst) && !starts_->lets_go(inst)) { run_owing(inst, *from); }
            std::erase_if(state_.started, [&](const auto& one) { return from->covers(one.of); });
            return;
        }
        case tag::call:
        case tag::field_call:
        case tag::for_iter:
        case tag::await_future:
        case tag::builtin:      break;
        default:                return;
        }
        const auto found{starts_->started_by(inst, state_.aims)};
        for (const auto& at : found.now) { start_frame(inst, at); }
        // A frame that goes nowhere the check follows may run at once
        if (starts_->is_bound(inst)) { return; }
        for (const auto& at : found.later) { start_frame(inst, at); }
    }

    // Forgets what is known of a local, which is given a value anew
    auto forget_started(const started_frames::held_at& at) -> void {
        std::erase_if(state_.started, [&](const auto& one) { return at.covers(one.of); });
        std::erase_if(state_.owing, [&](const auto& one) { return at.covers(one.first); });
        std::erase_if(state_.aims, [&](const auto& one) { return at.covers(one.first); });
    }

    // Notes what the frames in `given` were lent, now that they are at `to`, or what it borrows
    auto put_frame(const started_frames::held_at& to, ref given) -> void {
        const auto made{as_inst(given)};
        if (made && mod_.tag_of(*made) == tag::move) {
            const auto from{starts_->place_of(mod_.data_of(*made).un.operand)};
            auto       owed{from ? owed_by(*from) : std::vector<started_frames::held_at>{}};
            for (auto& lent : owed) { state_.owing.emplace_back(to, std::move(lent)); }
        } else if (made && starts_->makes_frame(*made)) {
            for (auto& lent : starts_->started_by(*made, state_.aims).later) {
                state_.owing.emplace_back(to, std::move(lent));
            }
            return;
        }
        // A borrow that was moved leads where it did
        note_aims(to, starts_->led_by(given, state_.aims));
    }

    // Notes what the borrows in the value put at `to` lead to, by their place in it
    auto note_aims(const started_frames::held_at&                                       to,
                   std::vector<std::pair<analyzer::part_path, started_frames::held_at>> led)
        -> void {
        for (auto& [path, at] : led) {
            if (at.root == to.root) { continue; }
            auto from{to};
            from.path.insert(from.path.end(), path.begin(), path.end());
            const std::pair aim{std::move(from), std::move(at)};
            if (!std::ranges::contains(state_.aims, aim)) { state_.aims.emplace_back(aim); }
        }
    }

    auto replace_frame(inst_id store) -> void {
        const auto& d{mod_.data_of(store)};
        const auto  to{starts_->place_of(d.bin.lhs)};
        const auto  type{type_of(d.bin.rhs)};
        if (!to) { return; }
        // One given another borrow leads there from now on, and what it led to stays
        if (type && types::pointee_of(*type)) {
            auto led{starts_->led_by(d.bin.rhs, state_.aims)};
            std::erase_if(state_.aims, [&](const auto& one) { return to->covers(one.first); });
            return note_aims(*to, std::move(led));
        }
        // Only a place that is sure to be the one is known to hold another now
        const auto places{starts_->resolve(*to, state_.aims)};
        const auto led{starts_->led_by(d.bin.rhs, state_.aims)};
        if (places.size() == 1) { forget_started(places.front()); }
        for (const auto& at : places) {
            put_frame(at, d.bin.rhs);
            note_aims(at, led);
        }
    }

    [[nodiscard]] auto owed_by(const started_frames::held_at& at) const
        -> std::vector<started_frames::held_at> {
        std::vector<started_frames::held_at> out;
        for (const auto& [holder, lent] : state_.owing) {
            if (holder.meets(at)) { out.emplace_back(lent); }
        }
        return out;
    }

    // Starts what the futures at `at` were lent
    auto run_owing(inst_id inst, const started_frames::held_at& at) -> void {
        for (const auto& lent : owed_by(at)) { start_frame(inst, lent); }
    }

    auto start_frame(inst_id inst, const started_frames::held_at& first) -> void {
        std::vector<started_frames::held_at> pending{first};
        std::vector<started_frames::held_at> seen;
        while (!pending.empty()) {
            const auto at{std::move(pending.back())};
            pending.pop_back();
            if (std::ranges::contains(seen, at)) { continue; }
            seen.emplace_back(at);
            const bool known{
                std::ranges::contains(state_.started, at, &path_state::started_at::of)};
            if (!known) {
                state_.started.emplace_back<path_state::started_at>({.of = at, .at = inst});
            }
            std::ranges::move(owed_by(at), std::back_inserter(pending));
        }
    }

    [[nodiscard]] auto step_borrows(inst_id inst, tag t) -> bool {
        now_ = inst;
        lent_now_.clear();
        const auto& d{mod_.data_of(inst)};
        // An operator a type defines is a method call on its left side
        if (a_.operator_calls_.contains(inst)) {
            call(inst, true);
            return true;
        }
        switch (t) {
        case tag::alloc_mut: hold(inst, {}); return true;
        case tag::let_value: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            const auto init{rec.ref_field()};
            const auto type{type_of(inst_ref(inst))};
            if (init) { touch_parts(inst, *init); }
            const auto parts{init ? parts_in(*init) : located{}};
            hold(inst, init && type ? value_for(inst, *init, *type) : slot_loans{});
            if (const auto p{init && type ? place_of(inst_ref(inst)) : stdx::none}) {
                place_parts(*p, parts);
            }
            return true;
        }
        case tag::bind: bind(inst); return true;
        case tag::store:
            if (!is_done_in_place(inst)) { store(inst, d.bin.lhs, d.bin.rhs); }
            return true;
        case tag::load:
        case tag::deref:
        case tag::field_val:
        case tag::elem_val:  {
            if (t == tag::field_val) { read_length(inst); }
            if (a_.viewed_.contains(inst)) {
                made_.erase(inst);
                run_view(inst, d.bin.lhs);
            }
            const auto p{place_of(inst_ref(inst))};
            if (!p) { return true; }
            const auto loans{loans_at(*p)};
            const bool dropped{next_ && mod_.tag_of(*next_) == tag::discard};
            use_way(inst, *p);
            touch(inst, *p, false);
            if (!dropped) { use(inst, loans); }
            made_.insert_or_assign(inst, loans);
            return true;
        }
        case tag::field_ptr:
        case tag::elem_ptr:
            if (t == tag::field_ptr) { read_length(inst); }
            if (t == tag::elem_ptr) { run_view(inst, *a_.record(inst).ref_field()); }
            if (const auto p{place_of(inst_ref(inst))}) { use_way(inst, *p); }
            return true;
        case tag::move: {
            auto p{place_of(d.un.operand)};
            if (!p) { return true; }
            touch(inst, *p, true);
            // Memory taken along with what owned it borrows nothing
            p->owned.clear();
            made_.insert_or_assign(inst, use_place_value(inst, *p));
            end_moved(inst, *p);
            return true;
        }
        case tag::ref_of: {
            const auto operand{*a_.record(inst).ref_field()};
            const auto type{type_of(inst_ref(inst))};
            const auto p{place_of(operand)};
            const bool slices{type && type->get_kind() == types::type_kind::SLICE};
            const auto made_here{as_inst(operand)};
            // `&.{ a, b }` gets its type from where it goes, or is a slice of what it makes
            if ((!type || slices) && made_here && is_made_here(*made_here)) {
                const auto given{all_of(loans_of(operand))};
                made_.insert_or_assign(inst, slot_loans{lend_temporary(inst, *made_here), given});
                return true;
            }
            if (!p || !type || type->get_kind() != types::type_kind::REFERENCE) { return true; }
            touch(inst, *p, !type->is_constant());
            if (!type->is_constant()) { lose_verdicts(*p); }
            auto made{borrowed(inst, *p)};
            if (type->is_constant()) { read_only(inst, made.front()); }
            make(inst, std::move(made));
            return true;
        }
        case tag::address_of:
            if (const auto p{place_of(*a_.record(inst).ref_field())}) {
                use_way(inst, *p);
                lose_verdicts(*p);
            }
            return true;
        case tag::slice: {
            run_view(inst, *a_.record(inst).ref_field());
            auto p{viewed_place(inst, place_of(*a_.record(inst).ref_field()))};
            if (!p) { return true; }
            if (p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
            use_way(inst, *p);
            touch(inst, *p, false);
            const bool views{p->type->get_kind() == types::type_kind::ARRAY};
            auto       made{views ? borrowed(inst, *p) : use_place_value(inst, *p)};
            const auto type{type_of(inst_ref(inst))};
            if (type && type->is_constant() && !made.empty()) { read_only(inst, made.front()); }
            make(inst, std::move(made));
            return true;
        }
        case tag::closure:         capture(inst); return true;
        case tag::call:            call(inst, false); return true;
        case tag::field_call:      call(inst, true); return true;
        case tag::init_struct:
        case tag::init_array:
        case tag::array_lit:
        case tag::with_init:       init_struct(inst, t); return true;
        case tag::condbr:
        case tag::condbr_comptime:
        case tag::unwrap_branch:   {
            auto       rec{a_.record(inst)};
            const auto tested{*rec.ref_field()};
            use(inst, t == tag::unwrap_branch ? slot_loans{} : loans_of(tested));
            const auto then_body{rec.body_field()};
            const auto else_body{rec.body_field()};
            if (t == tag::unwrap_branch) {
                captured_from_.emplace_back<capture_source>({{tested}});
            }
            const auto before{state_};
            assume(tested, true);
            auto       holds{std::exchange(state_, before)};
            const auto outer{std::exchange(failing_, failure_tested(tested))};
            // `return .ok(x)` runs no `errdefer`
            const bool succeeds{failing_ && failing_ != outer && is_success(*failing_)};
            auto       taken{succeeds ? walked{} : walk(then_body, std::move(holds))};
            failing_ = outer;
            state_   = before;
            assume(tested, false);
            if (t == tag::unwrap_branch) { drop_failed(tested); }
            auto without{std::move(state_)};
            auto other{walk(else_body, std::move(without))};
            if (t == tag::unwrap_branch) { captured_from_.pop_back(); }
            return arrive(inst, {std::move(taken), std::move(other)});
        }
        case tag::bool_and:
        case tag::bool_or:  {
            auto       rec{a_.record(inst)};
            const auto lhs{*rec.ref_field()};
            const bool both{t == tag::bool_and};
            DISCARD(use_value(inst, lhs));
            const auto before{state_};
            assume(lhs, both);
            auto run{walk(rec.body_field(), std::move(state_))};
            state_ = before;
            assume(lhs, !both);
            // The left side alone settles it there
            walked rest{.state = std::move(state_)};
            rest.says.never[both ? 1 : 0] = true;
            return arrive(inst, {std::move(run), std::move(rest)});
        }
        case tag::eval_branch: {
            auto rec{a_.record(inst)};
            rec.skip_body();
            return arrive(inst, {walk(rec.body_field(), std::move(state_))});
        }
        case tag::block:
        case tag::block_comptime: {
            auto rec{a_.record(inst)};
            rec.skip_str();
            const bool outer{std::exchange(at_comptime_, at_comptime_ || t == tag::block_comptime)};
            const auto restore{gsl::finally([&] { at_comptime_ = outer; })};
            targets_.emplace_back<jump_target>({inst, open_.size()});
            auto out{walk(rec.body_field(), std::move(state_))};
            targets_.pop_back();
            return arrive(inst, {std::move(out), take(breaks_, inst)});
        }
        case tag::drops:
            read_result(inst);
            drop(inst);
            return true;
        case tag::drop_temps:
            read_result(inst);
            drop_temps(inst);
            return true;
        case tag::temps:
        case tag::drop_subject: return true;
        case tag::release:      {
            const auto after{state_};
            auto       out{walk(a_.record(inst).body_field(), state_)};
            return arrive(inst, {std::move(out), walked{.state = after}});
        }
        case tag::break_to: {
            auto value{loans_of(d.bin.rhs)};
            auto given{shape_of(d.bin.rhs)};
            auto says{verdict_of(d.bin.rhs)};
            leave(
                breaks_, *as_inst(d.bin.lhs), std::move(value), std::move(given), std::move(says));
            return false;
        }
        case tag::repeat: leave(repeats_, *as_inst(d.un.operand), {}, {}, {}); return false;
        case tag::ret:
            note_verdict(inst, verdict_of(d.un.operand));
            // A failure carries nothing of what its `errdefer`s freed
            if (failing_ && as_inst(d.un.operand) == failing_) {
                const auto p{place_of(d.un.operand)};
                const auto failure{p ? field_of(*p, "err") : stdx::none};
                if (failure) { return_loans(inst, loans_at(*failure)); }
                return false;
            }
            return_loans(inst, returned(inst, d.un.operand));
            check_result(inst, d.un.operand);
            note_returned(inst, d.un.operand);
            if (const auto gives{sig_ ? given_type() : stdx::none}) {
                const auto given{value_for(inst, d.un.operand, *gives)};
                const auto parts{parts_in(d.un.operand)};
                for (u32 s{0}; s < given.size(); ++s) {
                    for (const auto id : given[s]) {
                        bool placed{false};
                        for (const auto& [of, path] : parts) {
                            if (of != id) { continue; }
                            note_leading({id}, stdx::none, s, path);
                            placed = true;
                        }
                        if (!placed) { note_leading({id}, stdx::none, s); }
                    }
                }
                note_frames(given);
            }
            note_lent();
            return false;
        case tag::ret_residual:
            note_verdict(inst, {.never = {false, true}});
            return_loans(inst, loans_of(d.un.operand));
            note_failure_leads(d.un.operand);
            return false;
        case tag::unreachable: return false;
        case tag::loop:        return loop(inst);
        case tag::for_iter:    return for_loop(inst);
        case tag::match:       return match(inst);
        case tag::discard:     return true;
        case tag::residual:    {
            made_.insert_or_assign(inst, residual_loans(inst));
            // What an `errdefer` runs before it is given back may end it
            state_.held.insert_or_assign(inst, made_.at(inst));
            return true;
        }
        case tag::builtin:
            // What a body gives comes from its frame, not from what it is resumed with
            if (static_cast<syntax::builtin_t>(a_.record(inst).u32_field()) ==
                syntax::builtin_t::RESUME) {
                each_operand(inst, [&](ref r) { DISCARD(use_value(inst, r)); }, [](auto) {});
                make(inst, {});
                return true;
            }
            if (const auto which{static_cast<syntax::builtin_t>(a_.record(inst).u32_field())};
                which == syntax::builtin_t::MEMCPY || which == syntax::builtin_t::MEMMOVE) {
                copy_items(inst);
                return true;
            }
            // The type of a number may not be known yet, but it borrows nothing
            if (gives_number(static_cast<syntax::builtin_t>(a_.record(inst).u32_field()))) {
                each_operand(inst, [&](ref r) { DISCARD(use_value(inst, r)); }, [](auto) {});
                make(inst, {});
                return true;
            }
            break;
        default: break;
        }

        // Anything else uses what it is given, and may keep all of it in what it makes
        slot_loans         given;
        std::vector<shape> whole;
        each_operand(
            inst,
            [&](ref r) {
                for (auto& slot : use_value(inst, r)) { given.emplace_back(std::move(slot)); }
                whole.emplace_back(shape_of(r));
            },
            [](auto) {});
        if (t == tag::gen_yield && a_.fn_ && a_.fn_->generator) {
            const auto yielded{*a_.record(inst).ref_field()};
            check_result(inst, yielded);
            const auto items{value_for(inst, yielded, *a_.fn_->generator->yields)};
            return_loans(inst, items);
            for (u32 s{0}; s < items.size(); ++s) { note_leading(items[s], stdx::none, s); }
            if (sig_) { note_refills({}); }
        }
        // What a cancelled frame runs leaves the function, so nothing after sees it
        const bool leaves{t == tag::await_future || t == tag::gen_start || t == tag::gen_yield};
        std::vector<slot_loans> gives;
        // A future's body may have done it at any time until now
        if (t == tag::await_future) {
            outcomes_ = {};
            const auto frames{frames_in(all_of(given))};
            run_together(inst, frames, all_of(given));
            for (const auto which : frames) {
                gives.emplace_back(led_by(inst, deferred_[which], false));
                // This is suspended wherever what it waits for is, which holds on to that
                note_leading(deferred_[which].held, stdx::none, body_borrows::leading::IN_FRAME);
                own_borrows_.cancels_with_held =
                    own_borrows_.cancels_with_held || cancels_with_held(deferred_[which]);
            }
            awaited_.insert_or_assign(inst, outcomes_);
            const auto future{*a_.record(inst).ref_field()};
            const auto held{type_of(future)};
            for (const auto id : all_of(given)) {
                if (later_.contains(id)) { invalidate_lent(inst, id, all_of(given)); }
                const auto freed{freed_later_.find(id)};
                if (freed == freed_later_.end()) { continue; }
                // One awaited through another future says nothing of whether the call failed
                const auto says{verdict_of(future)};
                const bool told{freed->second &&
                                std::ranges::binary_search(says.rules_out.front(), *freed->second)};
                end_freed(
                    inst, {.loans = {{id}}}, true, told ? freed->second : stdx::option<u32>{});
            }
            // One written out may change whatever it borrows to write
            const auto  of{held ? types::pointee_of(*held) : stdx::none};
            const auto& polled{of ? *of : *held};
            if (held && polled.get_kind() != types::type_kind::FRAME) {
                auto p{place_of(future)};
                // What a reference to it leads to is the future, which only its owner may keep
                if (p && p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
                for (const auto id : p ? written_through(*p, false) : loan_set{}) {
                    invalidate_lent(inst, id, all_of(given), false);
                }
            }
            run_others(inst, stdx::none);
            end_lending(all_of(given));
        }
        if (leaves) { suspend(); }
        flow_state out{state_};
        // `x?` leaves with a failure, and goes on past `x?` and `x!` with a success
        const auto unwrapped{t == tag::unwrap ? a_.record(inst).ref_field() : stdx::none};
        each_operand(
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> nested) {
                const auto before{state_};
                if (unwrapped) { assume(*unwrapped, false); }
                const auto outer{std::exchange(propagated_, given)};
                const auto outer_from{std::exchange(propagating_, unwrapped)};
                const auto outer_cancel{std::exchange(cancelling_, cancelling_ || leaves)};
                const auto restore{gsl::finally([&] {
                    propagated_  = outer;
                    propagating_ = outer_from;
                    cancelling_  = outer_cancel;
                })};
                auto       failed{std::move(state_)};
                auto       ended{walk(nested, std::move(failed)).state};
                if (!leaves) { out = merge(std::move(out), std::move(ended)); }
                state_ = before;
            });
        state_ = std::move(*out);
        if (unwrapped) { assume(*unwrapped, true); }
        if (t == tag::builtin && !whole.empty() &&
            static_cast<syntax::builtin_t>(a_.record(inst).u32_field()) ==
                syntax::builtin_t::ASSERT) {
            auto rec{a_.record(inst)};
            rec.skip_u32();
            assume(rec.refs_field().front(), true);
        }
        const auto type{type_of(inst_ref(inst))};
        if (t == tag::await_future && type) {
            const auto future{*a_.record(inst).ref_field()};
            if (const auto from{type_of(future)}) {
                auto made{output_of(whole.front().loans, *from, *type)};
                for (const auto& given_by : gives) { add_given(made, given_by); }
                made_.insert_or_assign(inst, std::move(made));
                return true;
            }
        }
        // What only passes one value on keeps its parts
        if (type && whole.size() == 1) {
            made_.insert_or_assign(inst, laid_out(whole.front(), *type));
        } else {
            make(inst, std::move(given));
        }
        return true;
    }

    // `@memcpy(to, from)` gives each item of `to` what those of `from` borrow
    auto copy_items(inst_id inst) -> void {
        std::vector<ref> given;
        each_operand(inst, [&](ref r) { given.emplace_back(r); }, [](auto) {});
        for (const auto r : given) { DISCARD(use_value(inst, r)); }
        if (given.size() < 2) { return; }
        const auto element{[&](ref r) {
            const auto view{as_inst(r)};
            const bool wrapped{view && mod_.tag_of(*view) == tag::mem_view};
            const auto p{place_of(wrapped ? mod_.data_of(*view).un.operand : r)};
            return p ? element_of(*p) : stdx::none;
        }};
        // What is written through `x[..]` is there in `x`
        auto written{given[0]};
        for (auto view{as_inst(written)}; view; view = as_inst(written)) {
            const auto t{mod_.tag_of(*view)};
            if (t == tag::mem_view) {
                written = mod_.data_of(*view).un.operand;
            } else if (t == tag::slice) {
                written = *a_.record(*view).ref_field();
            } else {
                break;
            }
        }
        const auto to{element(written)};
        const auto from{element(given[1])};
        if (!to || !from) { return; }
        touch(inst, *from, false);
        touch(inst, *to, true);
        const auto loans{loans_at(*from)};
        check_kept(inst, *to, loans);
        check_captured(inst, *to, loans);
        keep(*to, loans);
    }

    // What the `output` of a future carries: all it does, but for parts of a type both have
    [[nodiscard]] auto output_of(const slot_loans&  held,
                                 const types::type& from,
                                 const types::type& output) -> slot_loans {
        slot_loans out(slot_count(output));
        for (usize s{0}; s < out.size(); ++s) {
            bool shares{false};
            for (const auto& [part, index] : regions_.parts_holding(output, s)) {
                for (usize i{0}; i < held.size() && i < slot_count(from); ++i) {
                    const bool alike{std::ranges::any_of(
                        regions_.parts_holding(from, i), [&](const auto& other) {
                            return index == other.second &&
                                   types::is_same_unqualified(*part, *other.first);
                        })};
                    if (alike) { add_loans(out[s], held[i]); }
                    shares = shares || alike;
                }
                if (shares) { break; }
            }
            if (!shares) { out[s] = all_of(held); }
        }
        return out;
    }

    // Drops an exit's locals in order: each reads what its drop may, then ends what was lent of it
    auto drop(inst_id inst) -> void {
        const auto& drops{a_.comp_.ctx().drop_types};
        if (drops.empty()) { return; }
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (const auto local : rec.refs_field()) {
            const auto type{type_of(local)};
            if (type && types::needs_drop(drops, *type)) { drop_one(inst, *as_inst(local)); }
        }
    }

    auto drop_temps(inst_id inst) -> void {
        const auto dropped{a_.dropped_temps_.find(inst)};
        if (dropped == a_.dropped_temps_.end()) { return; }
        for (const auto temp : dropped->second) { drop_one(inst, temp); }
    }

    auto drop_one(inst_id at, inst_id root) -> void {
        const auto key{(u64{std::to_underlying(at)} << 32U) | std::to_underlying(root)};
        const auto gone{a_.undropped_.find(key)};
        const auto parts{gone == a_.undropped_.end() ? gsl::span<const analyzer::part_path>{}
                                                     : gsl::span{gone->second}};
        if (std::ranges::any_of(parts, [](const auto& path) { return path.empty(); })) { return; }
        analyzer::part_path path;
        if (const auto p{place_of(inst_ref(root))}) {
            const auto outer{std::exchange(dropping_, root)};
            const auto restore{gsl::finally([&] { dropping_ = outer; })};
            read_dropped(at, *p, parts, path);
            if (parts.empty()) { change_dropped(at, *p); }
        }
        end_loans({ending_kind::DROPPED, at},
                  [&](const loan& l) { return !l.through && l.of.root == root; });
    }

    // A type's own drop reads all it borrows, and one that only holds others what they do
    auto read_dropped(inst_id                              at,
                      const lent_place&                    p,
                      gsl::span<const analyzer::part_path> gone,
                      analyzer::part_path&                 path) -> void {
        const auto& drops{a_.comp_.ctx().drop_types};
        if (!types::needs_drop(drops, *p.type) || std::ranges::contains(gone, path)) { return; }
        const auto st{p.type->get_data().as_opt<types::struct_t>()};
        // An array or a union only drops what is in it
        const auto un{p.type->get_data().as_opt<types::union_t>()};
        const bool own{drops.contains(p.type.get())};
        if (!own && gone.empty() && p.type->get_kind() == types::type_kind::ARRAY) {
            if (const auto item{element_of(p)}) { read_dropped(at, *item, gone, path); }
            return;
        }
        if (!own && gone.empty() && un && !un->is_untagged) {
            for (const auto name : un->field_names) {
                if (const auto held{field_of(p, name)}) { read_dropped(at, *held, gone, path); }
            }
            return;
        }
        if (!st || own) {
            auto loans{loans_at(p)};
            // The drop of what holds a frame may resume it, where the frame's own only cancels it
            for (const auto which : frames_in(all_of(loans))) {
                const auto& run{deferred_[which]};
                const bool  is_frame{run.fn->generator &&
                                     types::is_same_unqualified(*run.fn->generator->type, *p.type)};
                if (!is_frame || cancels_with_held(run)) { continue; }
                for (auto& slot : loans) {
                    std::erase_if(slot, [&](u32 id) {
                        return std::ranges::binary_search(run.held, id) ||
                               std::ranges::binary_search(run.held, stands_for(id));
                    });
                }
            }
            use(at, loans);
            // With parts gone, each that is left is dropped by itself
            if (!gone.empty()) { change_dropped(at, p); }
            return;
        }
        for (const auto name : st->field_names) {
            path.emplace_back(name);
            if (const auto field{field_of(p, name)}) { read_dropped(at, *field, gone, path); }
            path.pop_back();
        }
    }

    // Ends what dropping the value at `p` changes through what it holds, as a buffer it flushes to
    auto change_dropped(inst_id at, const lent_place& p) -> void {
        const auto held{loans_at(p)};
        const bool any{
            std::ranges::any_of(all_of(held), [&](u32 id) { return !loans_[id].contents; })};
        const auto fn{any ? a_.comp_.dropped_by(*p.type) : stdx::none};
        const auto found{fn && a_.comp_.settle_body(*fn) ? a_.comp_.borrows_of(*fn) : stdx::none};
        if (!found) { return; }
        const auto changed{found->changed};
        const auto own{all_of(held)};
        for (const auto& one : changed) {
            // The function is given a borrow of the value, whose own slots follow it
            if (one.param != 0 || one.slot == 0 || one.slot > held.size()) { continue; }
            for (const auto id : held[one.slot - 1]) { change_lent(at, id, own); }
        }
    }

    auto use_place_value(inst_id at, const lent_place& p) -> slot_loans {
        auto loans{loans_at(p)};
        use_way(at, p);
        use(at, loans);
        return loans;
    }

    // A borrow of `p`: its own loan, then what `p` itself carries
    [[nodiscard]] auto borrowed(inst_id at, const lent_place& p, u32 part = 0) -> slot_loans {
        use_way(at, p);
        slot_loans out;
        out.emplace_back(lend(p, at, part));
        for (auto& slot : loans_at(p)) { out.emplace_back(std::move(slot)); }
        return out;
    }

    // The value being returned that `tested` finds to be a failure, which runs the `errdefer`s
    [[nodiscard]] auto failure_tested(ref tested) const -> stdx::option<inst_id> {
        const auto asks{as_inst(tested)};
        if (!asks || mod_.tag_of(*asks) != tag::failure_is_set) { return failing_; }
        const auto failure{as_inst(mod_.data_of(*asks).un.operand)};
        return failure ? as_inst(mod_.data_of(*failure).un.operand) : stdx::none;
    }

    // Ends what was lent of the value at `p`, which goes somewhere else
    auto end_moved(inst_id at, const lent_place& p) -> void {
        if (p.through || p.raw) { return; }
        const auto& own{p.bases.front()};
        end_loans({ending_kind::MOVED, at}, [&](const loan& l) {
            return !l.through && l.of.root == own.root && starts_with(l.of.path, own.path);
        });
    }

    // Whether the value returned is written as one that can't be a failure
    [[nodiscard]] auto is_success(inst_id value) const -> bool {
        auto at{stdx::option<inst_id>{value}};
        if (mod_.tag_of(*at) == tag::ret_value) { at = as_inst(mod_.data_of(*at).un.operand); }
        if (at && mod_.tag_of(*at) == tag::call) { at = as_inst(*a_.record(*at).ref_field()); }
        if (!at || mod_.tag_of(*at) != tag::implicit_access) { return false; }
        const auto name{mod_.string(mod_.data_of(*at).str)};
        return name == "ok" || name == "some";
    }

    // Goes on from the paths that arrive after `inst`, whose value is what any of them gave
    [[nodiscard]] auto arrive(inst_id inst, std::vector<walked> paths) -> bool {
        flow_state           out;
        slot_loans           value;
        shape                given;
        verdict              says;
        std::vector<meeting> met;
        for (auto& path : paths) {
            if (!path.state) { continue; }
            settle(path.state, path.yielded);
            met.emplace_back<meeting>({*path.state, &path.yielded, path.shapes});
        }
        keep_apart(met);
        for (auto& path : paths) {
            if (!path.state) { continue; }
            std::ranges::move(path.shapes, std::back_inserter(given.either));
            says = out ? join(says, out->open, path.says, path.state->open) : std::move(path.says);
            out  = join(std::move(out), path.state);
            if (value.size() < path.yielded.size()) { value.resize(path.yielded.size()); }
            for (usize i{0}; i < path.yielded.size(); ++i) { add_loans(value[i], path.yielded[i]); }
        }
        if (!out) { return false; }
        state_ = std::move(*out);
        set_verdict(inst, std::move(says));
        if (const auto type{type_of(inst_ref(inst))}) {
            made_.insert_or_assign(inst, laid_out(given, *type));
        } else {
            make(inst, std::move(value));
            shapes_.insert_or_assign(inst, std::move(given));
        }
        return true;
    }

    [[nodiscard]] auto shape_of(ref r) -> shape {
        if (const auto inst{as_inst(r)}) {
            if (const auto found{shapes_.find(*inst)}; found != shapes_.end()) {
                return found->second;
            }
        }
        const auto type{type_of(r)};
        const auto closure{type ? closure_in(*type) : stdx::none};
        const bool captures{closure && !closure->captures.empty()};
        return {.loans   = loans_of(r),
                .closure = captures ? stdx::option<ref>{r} : stdx::none,
                .type    = type};
    }

    // The closure a value of `type` is, which a capturing generic's type keeps behind it
    [[nodiscard]] auto closure_in(const types::type& type) const
        -> stdx::option<const types::closure_t&> {
        const auto  generic{a_.comp_.closure_generic(type)};
        const auto& env{generic && generic->env ? *generic->env->type : type};
        return env.get_data().as_opt<types::closure_t>();
    }

    [[nodiscard]] static auto is_erased_fn(const types::type& type) -> bool {
        const auto fn{type.get_data().as_opt<types::function>()};
        return fn && fn->erased;
    }

    // Lends the closure `r` to the `dyn Fn` it becomes, a literal's own from the temporary it is
    [[nodiscard]] auto lend_closure(ref r) -> loan_set {
        const auto made{*as_inst(r)};
        const auto p{place_of(r)};
        if (p && p->bases.front().root != made) { return lend(*p, now_, ERASED_CLOSURE); }
        const auto key{(u64{std::to_underlying(made)} << 32U) | ERASED_CLOSURE};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) { loans_.emplace_back<loan>({.made = made, .of = {.root = made}}); }
        remake(known->second);
        return {known->second};
    }

    // What `given` carries once it is a `type`
    [[nodiscard]] auto laid_out(const shape& given, const types::type& type) -> slot_loans {
        slot_loans out(slot_count(type));
        const auto merge{[&](const slot_loans& more) {
            for (usize i{0}; i < out.size() && i < more.size(); ++i) { add_loans(out[i], more[i]); }
        }};
        for (const auto& path : given.either) { merge(laid_out(path, type)); }

        const auto& data{type.get_data()};
        const auto  st{data.as_opt<types::struct_t>()};
        const auto  un{data.as_opt<types::union_t>()};
        const auto  array{data.as_opt<types::array>()};
        for (const auto& [name, value] : given.fields) {
            if (array) {
                merge(laid_out(value, array->underlying));
                continue;
            }
            const auto index{st   ? index_of(st->field_names, name)
                             : un ? index_of(un->field_names, name)
                                  : stdx::none};
            const auto field{!index ? stdx::none : st ? st->fields[*index] : un->fields[*index]};
            if (!field) {
                const auto all{all_within(value)};
                for (auto& slot : out) { add_loans(slot, all); }
                continue;
            }
            const auto to{slots_within(type, *index)};
            auto       laid{laid_out(value, *field)};
            const auto own{owned_within(type, *index)};
            for (usize s{0}; s < own.size() && s < laid.size(); ++s) {
                if (own[s]) { check_given(*own[s], laid[s], stdx::none); }
                if (own[s] == memory::OWNED) { laid[s] = sources_in(laid[s]); }
            }
            take_sources(*field, type, to, laid);
            for (usize s{0}; s < to.size() && s < laid.size(); ++s) {
                if (to[s] && *to[s] < out.size()) { add_loans(out[*to[s]], laid[s]); }
            }
        }
        const bool erases{given.type && owns_erased(type) && !owns_erased(*given.type)};
        merge(given.merged ? adapt(given.loans, out.size())
              : erases     ? adapt_erased(given.loans, *given.type, type)
                           : adapt_to(given.loans, type));
        if (given.closure && is_erased_fn(type) && !out.empty()) {
            add_loans(out.front(), lend_closure(*given.closure));
        }
        return out;
    }

    // The loans among `loans` of allocated memory, and of what it was taken from
    [[nodiscard]] auto sources_in(const loan_set& loans) const -> loan_set {
        loan_set out;
        for (const auto id : loans) {
            if (!loans_[id].allocated) { continue; }
            add_loans(out, {id});
            for (const auto other : loans) {
                const auto& from{loans_[other]};
                if (!from.contents && std::ranges::contains(loans_[id].places, from.of)) {
                    add_loans(out, {other});
                }
            }
        }
        return out;
    }

    // An allocator kept for the memory a value owns stands for memory taken from it
    auto take_sources(const types::type&                 field,
                      const types::type&                 owner,
                      gsl::span<const stdx::option<u32>> to,
                      slot_loans&                        laid) -> void {
        const auto from{regions_.slots_of(field)};
        const auto into{regions_.slots_of(owner)};
        for (usize s{0}; s < from.size() && s < to.size() && s < laid.size(); ++s) {
            if (!from[s].allocates || !to[s] || *to[s] >= into.size() ||
                into[*to[s]].what != comp::region_slot::kind::ORIGIN) {
                continue;
            }
            add_loans(laid[s], allocation(now_, static_cast<u32>(s), laid[s]));
        }
    }

    // Memory that may come from the allocators among the slots of `type`, which `loans` are of
    [[nodiscard]] auto
    allocations_in(inst_id at, const slot_loans& loans, const types::type& type, usize group)
        -> loan_set {
        loan_set   out;
        const auto slots{regions_.slots_of(type)};
        for (usize s{0}; s < slots.size() && s < loans.size(); ++s) {
            if (!slots[s].allocates) { continue; }
            add_loans(out, allocation(at, static_cast<u32>((group << 8U) | s), loans[s]));
        }
        return out;
    }

    // Memory taken from the allocator whose own loans are `from`, a source of its own
    [[nodiscard]] auto allocation(inst_id at, u32 part, const loan_set& from) -> loan_set {
        std::vector<place_base> places;
        for (const auto id : from) {
            const auto& lent{loans_[id]};
            const auto  in{lent.contents ? gsl::span<const place_base>{lent.places}
                                         : gsl::span<const place_base>{&lent.of, 1}};
            for (const auto& place : in) {
                if (!std::ranges::contains(places, place)) { places.emplace_back(place); }
            }
        }
        const auto key{(u64{std::to_underlying(at)} << 32U) | part};
        const auto [known, fresh]{allocations_.try_emplace(key, static_cast<u32>(loans_.size()))};
        const auto id{known->second};
        if (fresh) {
            loans_.emplace_back<loan>(
                {.made      = at,
                 .of        = places.empty() ? place_base{.root = at} : places.front(),
                 .through   = true,
                 .contents  = true,
                 .places    = std::move(places),
                 .allocated = true,
                 .sources   = from,
                 .piece     = place_base{.root = at,
                                         .path = {a_.comp_.lasting_name(fmt::format("@{}", id))}}});
            return {id};
        }
        add_loans(loans_[id].sources, from);
        auto& all{loans_[id].places};
        for (auto& place : places) {
            if (!std::ranges::contains(all, place)) { all.emplace_back(std::move(place)); }
        }
        renew(id);
        // One that is still held is another turn's, and nothing tells the two apart
        const bool held{std::ranges::any_of(state_.held, [&](const auto& local) {
            return std::ranges::any_of(local.second, [&](const loan_set& slot) {
                return std::ranges::binary_search(slot, id);
            });
        })};
        loans_[id].many = loans_[id].many || held;
        return {id};
    }

    [[nodiscard]] static auto all_within(const shape& given) -> loan_set {
        auto out{all_of(given.loans)};
        for (const auto& [name, value] : given.fields) { add_loans(out, all_within(value)); }
        for (const auto& path : given.either) { add_loans(out, all_within(path)); }
        return out;
    }

    using pending = ankerl::unordered_dense::map<inst_id, walked>;

    auto leave(pending& jumps, inst_id target, slot_loans value, shape given, verdict says)
        -> void {
        const auto to{std::ranges::find(targets_, target, &jump_target::inst)};
        const auto from{to == targets_.end() ? 0UZ : to->open};
        for (usize i{from}; i < open_.size(); ++i) { end_scope(open_[i]); }
        for (const auto& [waits, depth] : waiting_) {
            if (depth > from) { state_.held.erase(waits); }
        }
        auto&      arrived{jumps[target]};
        flow_state from_here{std::move(state_)};
        settle(from_here, value);
        if (arrived.state && from_here) {
            std::array paths{meeting{*arrived.state, &arrived.yielded, arrived.shapes},
                             meeting{*from_here, &value, gsl::span{&given, 1}}};
            keep_apart(paths);
        }
        arrived.says  = arrived.state
                            ? join(arrived.says, arrived.state->open, says, from_here->open)
                            : std::move(says);
        arrived.state = join(std::move(arrived.state), from_here);
        if (arrived.yielded.size() < value.size()) { arrived.yielded.resize(value.size()); }
        for (usize i{0}; i < value.size(); ++i) { add_loans(arrived.yielded[i], value[i]); }
        arrived.shapes.emplace_back(std::move(given));
    }

    [[nodiscard]] static auto take(pending& jumps, inst_id target) -> walked {
        const auto it{jumps.find(target)};
        if (it == jumps.end()) { return {}; }
        auto arrived{std::move(it->second)};
        jumps.erase(it);
        return arrived;
    }

    // Reads what a `ret` gives through a reference, ahead of what `inst` ends on the way there
    auto read_result(inst_id inst) -> void {
        const auto exit{a_.exits_.find(inst)};
        if (exit == a_.exits_.end() || !a_.read_results_.contains(exit->second)) { return; }
        const auto& gen{a_.fn_->generator};
        read_result_ = value_for(
            inst, mod_.data_of(exit->second).un.operand, gen ? *gen->yields : *a_.fn_->return_type);
    }

    // What `given` lends, and what turning it into the result's type does
    [[nodiscard]] auto returned(inst_id at, ref given) -> slot_loans {
        if (a_.read_results_.contains(at)) { return read_result_; }
        auto out{loans_of(given)};
        if (!a_.fn_->infers_return && !a_.fn_->generator) {
            if (auto erased{all_of(value_for(at, given, *a_.fn_->return_type))}; !erased.empty()) {
                out.emplace_back(std::move(erased));
            }
        }
        return out;
    }

    // The function's locals end as it returns, so nothing it gives may borrow from them
    auto return_loans(inst_id at, const slot_loans& given) -> void {
        use(at, given);
        for (const auto id : all_of(given)) {
            if (loans_[id].through || state_.ended.contains(id)) { continue; }
            report(id, at, stdx::none);
        }
    }

    // The fix asking the caller for what lives as long as the program
    [[nodiscard]] auto static_fixes(stdx::option<u32> region) -> std::vector<diagnostic_fix> {
        std::vector<diagnostic_fix> fixes;
        if (!region) { return fixes; }
        if (auto fix{
                declaring_fix(sig_->regions[*region], {.what = comp::region_term::kind::STATIC})}) {
            fixes.emplace_back(std::move(*fix));
        }
        return fixes;
    }

    // Whether the signature lets what `region` borrows live as long as the program
    [[nodiscard]] auto may_be_static(u32 region) const -> bool {
        using kind = comp::region_term::kind;
        const auto& term{sig_->regions[region]};
        if (term.what == kind::STATIC || term.what == kind::HIDDEN || term.what == kind::ORIGIN ||
            term.unnamed) {
            return true;
        }
        for (u32 i{0}; i < sig_->regions.size(); ++i) {
            if (sig_->regions[i].what == kind::STATIC && sig_->flows(region, i)) { return true; }
        }
        return false;
    }

    // A field or an `argument` given memory that ends before what its type says it is does
    auto check_given(memory                      of,
                     const loan_set&             loans,
                     stdx::option<inst_id>       holder,
                     const stdx::option<source>& argument = stdx::none,
                     stdx::option<inst_id>       global   = stdx::none) -> void {
        const bool owned{of == memory::OWNED};
        const auto taken{owned ? sources_in(loans) : loan_set{}};
        for (const auto id : loans) {
            const auto& lent{loans_[id]};
            if (std::ranges::binary_search(taken, id)) { continue; }
            // A value's own memory may go back into it, and an argument may hand its over
            if (owned && (lent.region || (holder && *holder == lent.of.root))) { continue; }
            if (!lent.region && !owned) {
                if (const auto from{capture_of(lent)}) { note_once(own_borrows_.lasting, *from); }
                // Memory may be given away for good, but then nothing frees it
                if (lent.allocated && global) { note_kept(id, {.by = {}, .at = now_}); }
            }
            const bool fleeting{!owned && in_global(lent)};
            if (!fleeting && (lent.region ? may_be_static(*lent.region) : lent.through)) {
                continue;
            }
            if (!reported_.insert(id).second) { continue; }
            if (fleeting) {
                report_fleeting(lent, argument.value_or(mod_.src_of(now_)));
                continue;
            }
            const auto                   name{name_at(lent.of.root)};
            std::vector<diagnostic_note> notes;
            notes.emplace_back(a_.comp_.located_note(
                a_.u_, mod_.src_of(lent.made), fmt::format("`{}` is borrowed here", name)));
            // A type that can't name a region is bounded instead
            const bool unnameable{
                lent.region && (sig_->regions[*lent.region].what == comp::region_term::kind::LOST ||
                                sig_->regions[*lent.region].what == comp::region_term::kind::HELD)};
            a_.comp_.report_borrow(
                a_.u_,
                argument.value_or(mod_.src_of(now_)),
                sema::error::UNDECLARED_OUTLIVES,
                owned ? fmt::format("This is memory the value owns, by the field's `'self`, and it "
                                    "is given a borrow of `{}`; allocate it, or name a region for "
                                    "the field",
                                    name)
                : global && !lent.region
                    ? fmt::format("This keeps a borrow of {} in the global `{}`, which outlives it",
                                  is_named(lent.of.root) ? fmt::format("`{}`", name)
                                                         : std::string{"a temporary"},
                                  name_at(*global))
                : global
                    ? fmt::format("This keeps what `{}` borrows in the global `{}`, which lives as "
                                  "long as the program, and `{}` may not{}",
                                  name,
                                  name_at(*global),
                                  name,
                                  unnameable ? fmt::format("; ask for it, as in `where "
                                                           "@TypeOf({}): 'static`",
                                                           name)
                                             : std::string{})
                    : fmt::format("This lives as long as the program, by the {}'s `'static`, "
                                  "and it is given what `{}` borrows, which may not{}",
                                  argument ? "parameter" : "field",
                                  name,
                                  unnameable ? fmt::format("; ask for it, as in `where "
                                                           "@TypeOf({}): 'static`",
                                                           name)
                                             : std::string{}),
                std::move(notes),
                static_fixes(owned ? stdx::none : lent.region));
        }
    }

    // Whether `lent` is of what a mutable global holds, which a later call may release
    [[nodiscard]] auto in_global(const loan& lent) const -> bool {
        return lent.contents && !lent.allocated &&
               std::ranges::any_of(lent.places, [&](const place_base& place) {
                   return a_.mutable_globals_.contains(place.root);
               });
    }

    auto report_fleeting(const loan& lent, const source& at) -> void {
        const auto held{std::ranges::find_if(lent.places, [&](const place_base& place) {
            return a_.mutable_globals_.contains(place.root);
        })};
        const auto name{name_at(held->root)};
        a_.comp_.report_borrow(
            a_.u_,
            at,
            sema::error::BORROW_OUTLIVED,
            fmt::format("This is taken to live as long as the program, and it borrows what the "
                        "global `{0}` holds, which a later call may move or release; borrow `{0}` "
                        "itself, or copy it",
                        name),
            {a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is borrowed here")});
    }

    // Whether the body may treat what `region` borrows as if it were `wanted`
    [[nodiscard]] auto is_declared(u32 region, u32 wanted) const -> bool {
        // A type whose fields name no region says nothing to go against
        const auto silent{[&](u32 at) {
            using kind = comp::region_term::kind;
            const auto& term{sig_->regions[at]};
            return term.what == kind::HIDDEN || term.what == kind::ORIGIN || term.unnamed;
        }};
        return sig_->flows(region, wanted) || silent(region) || silent(wanted);
    }

    // Each borrow a result carries has to be one its signature says it may
    auto check_result(inst_id at, ref given) -> void {
        if (!sig_) { return; }
        // `: auto` says nothing to go against, and `: impl (I + 'a)` does
        const auto needs{mod_.region_requirements_of(a_.fn_->func)};
        if (a_.fn_->infers_return && (!needs || needs->result.empty())) { return; }
        const auto& gen{a_.fn_->generator};
        const auto  slots{value_for(at, given, gen ? *gen->yields : *a_.fn_->return_type)};
        if (slots.size() > sig_->result.size() || (!gen && slots.size() < sig_->result.size())) {
            return;
        }
        // A frame's own type ends with what it gives
        const auto first{sig_->result.size() - slots.size()};
        for (usize s{0}; s < slots.size(); ++s) {
            const bool owns{sig_->result_slots[first + s].what == comp::region_slot::kind::ORIGIN};
            for (const auto id : slots[s]) {
                if (owns && loans_[id].allocated) {
                    check_source(at, id, sig_->result[first + s], stdx::none);
                    continue;
                }
                if (in_global(loans_[id])) {
                    if (reported_.insert(id).second) {
                        report_fleeting(loan{loans_[id]}, mod_.src_of(at));
                    }
                    continue;
                }
                const auto& region{loans_[id].region};
                if (!region || std::ranges::any_of(sig_->result[first + s], [&](u32 wanted) {
                        return is_declared(*region, wanted);
                    })) {
                    continue;
                }
                report_undeclared(id, at, stdx::none, sig_->result_terms[first + s]);
            }
        }
    }

    // Whether memory that `id` lends comes from where the signature says what owns it may
    auto check_source(inst_id at, u32 id, gsl::span<const u32> wanted, stdx::option<inst_id> keeper)
        -> void {
        for (const auto& place : loans_[id].places) {
            const auto param{params_.find(place.root)};
            if (param == params_.end() || (keeper && *keeper == place.root)) { continue; }
            const auto& given{sig_->params[param->second]};
            // Its first step is the slot of the parameter that borrows it
            const auto step{place.path.empty() ? THROUGH : std::string_view{place.path.front()}};
            const auto slot{slot_behind(step)};
            if (slot >= given.regions.size()) { continue; }
            const auto region{given.regions[slot]};
            if (given.slots[slot].what == comp::region_slot::kind::ORIGIN ||
                std::ranges::any_of(wanted, [&](u32 to) { return sig_->flows(region, to); })) {
                continue;
            }
            if (!reported_.insert(id).second) { return; }
            const auto name{name_at(place.root)};
            a_.comp_.report_borrow(
                a_.u_,
                mod_.src_of(at),
                sema::error::UNDECLARED_OUTLIVES,
                keeper ? fmt::format("This keeps memory taken from `{0}` in `{1}`, which may "
                                     "outlive it; bound the region of `{0}`, as in `<'r: 'self>`",
                                     name,
                                     name_at(*keeper))
                       : fmt::format("This returns memory taken from `{0}`, which the signature "
                                     "doesn't say; take an allocator in place of `{0}`",
                                     name),
                {a_.comp_.located_note(a_.u_, mod_.src_of(loans_[id].made), "It is taken here")});
            return;
        }
    }

    // What the failure that a `?` gives back borrows, once turned into the error it gives
    [[nodiscard]] auto residual_loans(inst_id inst) -> slot_loans {
        // A test tells of its failure where it is, and gives it to no one
        const auto type{sig_ ? type_of(inst_ref(inst)) : stdx::none};
        const auto from{propagating_ ? type_of(*propagating_) : stdx::none};
        if (!type || !from) { return {}; }
        const auto converted{a_.converted_by_.find(inst)};
        if (converted == a_.converted_by_.end()) { return failure_of(propagated_, *from, *type); }
        const auto sig{signature_for(*converted->second)};
        if (!sig || sig->params.empty() || !sig->params.front().type) { return {}; }
        std::vector<argument> args(1);
        args.front().loans = failure_of(propagated_, *from, *sig->params.front().type);
        auto made{passed_through(inst, *sig, args, {})};
        lead_on(inst, *converted->second, args, stdx::none, made);
        return adapt_to(std::move(made), *type);
    }

    // What `held`, of type `from`, borrows by its failure alone, which is of type `failure`
    [[nodiscard]] auto failure_of(const slot_loans&  held,
                                  const types::type& from,
                                  const types::type& failure) -> slot_loans {
        const auto                            n{a_.comp_.nominal_of(from)};
        stdx::option<std::pair<usize, usize>> at;
        usize                                 first{n ? regions_.own_count(*n) : 0};
        for (const auto part :
             n ? regions_.type_arguments(*n) : std::vector<gsl::not_null<const types::type*>>{}) {
            const auto count{slot_count(*part)};
            // The last of them, as a `Result(T, T)` fails with its second
            if (types::is_same_unqualified(*part, failure)) { at.emplace(first, count); }
            first += count;
        }
        if (!at || at->first + at->second > held.size()) { return output_of(held, from, failure); }
        const auto begin{held.begin() + static_cast<isize>(at->first)};
        return {begin, begin + static_cast<isize>(at->second)};
    }

    // Notes what the failure `given` leads to, which the result holds as one of its parts
    auto note_failure_leads(ref given) -> void {
        const auto failure{type_of(given)};
        const auto result{sig_ ? given_type() : stdx::none};
        if (!failure || !result) { return; }
        const auto& gives{*result};
        const auto  loans{loans_of(given)};
        for (u32 s{0}; s < slot_count(gives); ++s) {
            for (const auto& [part, index] : regions_.parts_holding(gives, s)) {
                if (index < loans.size() && types::is_same_unqualified(*part, *failure)) {
                    note_leading(loans[index], stdx::none, s);
                }
            }
        }
    }

    // Notes what `loans`, given to a parameter's slot or to the result's, lead to behind a borrow
    auto note_leading(const loan_set&                   loans,
                      stdx::option<std::pair<u32, u32>> into,
                      u32                               result,
                      const stdx::option<place_path>&   field = stdx::none) -> void {
        const auto note{[&](const place_base& at) {
            if (mod_.tag_of(at.root) == tag::capture) {
                if (const auto by{captured_slot(at)}) {
                    note_once(own_borrows_.leads,
                              {.of_capture = true,
                               .from       = {mod_.data_of(at.root).un.aux, *by},
                               .into       = into,
                               .slot       = result,
                               .field      = field});
                }
                return;
            }
            const auto param{params_.find(at.root)};
            if (param == params_.end() || at.path.empty()) { return; }
            // What an argument itself lends is told by the signature, but for when a frame ran
            const bool kept_here{into && into->first == param->second};
            const bool direct{at.path.front() == THROUGH &&
                              (a_.fn_->generator || (field && !kept_here))};
            if (!direct && !is_behind_slot(at.path.front())) { return; }
            const auto  slot{slot_behind(at.path.front())};
            const auto& slots{sig_->params[param->second].slots};
            // Memory leads back to its allocator, which nothing done to what lies there changes
            if (slot >= slots.size() || slots[slot].allocates ||
                slots[slot].what == comp::region_slot::kind::ORIGIN) {
                return;
            }
            note_once(own_borrows_.leads,
                      {.of_capture = false,
                       .from       = {static_cast<u32>(param->second), slot},
                       .into       = into,
                       .slot       = result,
                       .field      = field});
        }};
        for (const auto id : loans) {
            if (!loans_[id].contents) { continue; }
            for (const auto& place : loans_[id].places) { note(place); }
            // A place is named by its fields, and the borrows on the way there by their slots
            for (const auto by : loans_[id].reached_by) { note(loans_[by].of); }
        }
    }

    // The fields of `base` that hold `id` in `slot`, where only some are known to
    [[nodiscard]] auto fields_of(const place_base& base, u32 slot, u32 id) const
        -> std::vector<place_path> {
        std::vector<place_path> out;
        const auto              all{state_.placed.find(base.root)};
        if (all == state_.placed.end() || !lent_by(base)) { return out; }
        for (const auto& one : all->second) {
            if (one.slot == slot && one.id == id && covers(base.path, one.field)) {
                out.emplace_back(one.field);
            }
        }
        return out;
    }

    // The same for what is stored at `p`, where that is something a parameter holds
    auto note_stored(const lent_place& p, const slot_loans& loans) -> void {
        for (auto base : p.bases) {
            const auto param{params_.find(base.root)};
            if (param == params_.end() || is_renamed(p, base)) { continue; }
            // An item at an index that isn't known may be any of the array's
            const auto named{named_steps(base.path)};
            if (named < base.path.size() && base.path[named] == ELEMENT) {
                base.path.resize(named);
            }
            const bool known{bool{lent_by(base)}};
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                if (!base.slots[i]) { continue; }
                const std::pair into{static_cast<u32>(param->second), *base.slots[i]};
                for (const auto id : loans[i]) {
                    const auto from{first_from(id)};
                    if (from && from->first == into.first && from->second != into.second) {
                        note_once(own_borrows_.mixed, into.first);
                    }
                    bool placed{false};
                    for (const auto& field : fields_of(base, *base.slots[i], id)) {
                        note_leading({id}, into, 0, past(field, 1));
                        placed = true;
                    }
                    if (!placed) {
                        note_leading({id},
                                     into,
                                     0,
                                     known ? stdx::option<place_path>{past(base.path, 1)}
                                           : stdx::none);
                    }
                }
            }
        }
    }

    // Whether `lent` is of what the closure captured by value, which goes when the closure does
    [[nodiscard]] auto is_of_own_capture(const loan& lent) -> bool {
        const auto root{lent.of.root};
        const auto env{a_.fn_->env};
        if (mod_.tag_of(root) != tag::capture || lent.region || !env) { return false; }
        const auto slot{mod_.data_of(root).un.aux};
        const auto field{slot < env->fields.size() ? env->fields[slot] : stdx::option<u32>{}};
        const auto type{type_of(inst_ref(root))};
        if (!field || !type) { return false; }
        // What a borrow captured leads to stays
        for (const auto step : lent.of.path) {
            if (step == THROUGH || is_behind_slot(step)) { return false; }
        }
        const auto& stored{
            *env->type->get_data().as<types::closure_t>().captures[*field].storage_type};
        return slot_count(stored) == slot_count(*type);
    }

    // Which of its parameters' borrows a function whose callers read its body gives back
    auto note_returned(inst_id at, ref given) -> void {
        const bool read{a_.fn_->is_literal || says_little(*a_.fn_, *sig_)};
        if (!sig_ || !read || a_.fn_->generator) { return; }
        const auto slots{value_for(at, given, *a_.fn_->return_type)};
        auto&      out{own_borrows_.returned};
        if (out.size() < slots.size()) { out.resize(slots.size()); }
        for (usize s{0}; s < slots.size(); ++s) {
            for (const auto id : slots[s]) {
                const auto& region{loans_[id].region};
                if (region && !std::ranges::contains(out[s], *region)) {
                    out[s].emplace_back(*region);
                }
                if (is_of_own_capture(loans_[id])) {
                    note_once(own_borrows_.of_captures, static_cast<u32>(s));
                }
            }
        }
    }

    // What is written to a capture stays there after the call, so nothing of this body's own may
    auto check_captured(inst_id at, const lent_place& p, const slot_loans& loans) -> void {
        if (p.raw) { return; }
        for (const auto& base : p.bases) {
            if (mod_.tag_of(base.root) != tag::capture) { continue; }
            const auto slot{mod_.data_of(base.root).un.aux};
            // Nothing is left of what was there before all of it is stored to
            const bool all{base.path.empty() || base.path == place_path{THROUGH}};
            if (p.bases.size() == 1 && is_exact(p, base) && all) {
                std::erase_if(state_.stored, [&](const auto& one) { return one.first == slot; });
            }
            for (const auto id : all_of(loans)) {
                const auto& lent{loans_[id]};
                if (lent.region) {
                    const std::pair kept{slot, *lent.region};
                    if (!may_be_static(*lent.region) &&
                        !std::ranges::contains(own_borrows_.kept, kept)) {
                        own_borrows_.kept.emplace_back(kept);
                    }
                } else if (!lent.through) {
                    report_undeclared(id, at, base.root, {});
                } else if (const auto from{capture_of(lent)}; from && *from != slot) {
                    if (const auto by{captured_slot(lent.of)}) {
                        if (lent.contents) { insert_sorted(state_.stored, std::pair{slot, id}); }
                        note_once(
                            own_borrows_.moved,
                            body_borrows::moving{
                                .from = *from, .slot = *by, .into = slot, .behind = lent.contents});
                    }
                }
            }
        }
    }

    template <typename T> static auto note_once(std::vector<T>& all, const T& one) -> void {
        if (!std::ranges::contains(all, one)) { all.emplace_back(one); }
    }

    // The slot of the capture that `lent` is a borrow of, or one it was captured with
    [[nodiscard]] auto capture_of(const loan& lent) const -> stdx::option<u32> {
        const auto root{lent.of.root};
        if (mod_.tag_of(root) != tag::capture) { return stdx::none; }
        return mod_.data_of(root).un.aux;
    }

    // The same where only what is there already tells which region each slot is
    auto check_kept_within(inst_id at, const lent_place& p, inst_id keeper, const slot_loans& loans)
        -> void {
        const auto held{loans_at(p)};
        for (usize i{0}; i < loans.size() && i < held.size(); ++i) {
            if (i < p.owned.size() && p.owned[i]) { continue; }
            stdx::option<u32> wanted;
            for (const auto known : held[i]) {
                if (const auto region{loans_[known].region}) { wanted = region; }
            }
            for (const auto id : loans[i]) {
                const auto& lent{loans_[id]};
                const bool  undeclared{lent.region && wanted &&
                                       std::ranges::none_of(held[i], [&](u32 known) {
                                          const auto& region{loans_[known].region};
                                          return region && is_declared(*lent.region, *region);
                                       })};
                if (undeclared || (!lent.region && !lent.through)) {
                    report_undeclared(
                        id, at, keeper, wanted ? sig_->regions[*wanted] : comp::region_term{});
                }
            }
        }
    }

    // What is written where a parameter's caller sees it has to live as long as its signature says
    auto check_kept(inst_id at, const lent_place& p, const slot_loans& loans) -> void {
        if (p.raw) { return; }
        for (const auto& base : p.bases) {
            if (!a_.mutable_globals_.contains(base.root) && !statics_.contains(base.root)) {
                continue;
            }
            for (const auto& slot : loans) {
                check_given(memory::STATIC, slot, stdx::none, stdx::none, base.root);
            }
        }
        if (!sig_ || !p.through) { return; }
        for (const auto& base : p.bases) {
            const auto param{params_.find(base.root)};
            if (param == params_.end()) { continue; }
            if (base.within) {
                check_kept_within(at, p, base.root, loans);
                continue;
            }
            const auto& regions{sig_->params[param->second].regions};
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (!slot || *slot >= regions.size()) { continue; }
                const auto& own{sig_->params[param->second].slots[*slot]};
                for (const auto id : loans[i]) {
                    const auto& lent{loans_[id]};
                    if (lent.allocated && own.what == comp::region_slot::kind::ORIGIN) {
                        const std::array wanted{regions[*slot]};
                        check_source(at, id, wanted, base.root);
                        continue;
                    }
                    const bool kept{lent.region ? !is_declared(*lent.region, regions[*slot])
                                                : !lent.through};
                    if (kept) {
                        report_undeclared(id, at, base.root, sig_->regions[regions[*slot]]);
                    }
                }
            }
        }
    }

    auto store(inst_id at, ref lhs, ref rhs) -> void {
        auto p{place_of(lhs)};
        if (!p) {
            DISCARD(use_value(at, rhs));
            return;
        }
        // Past its declaration, storing to a reference writes what it refers to
        const auto local{as_inst(lhs)};
        const bool declares{local && mod_.tag_of(*local) == tag::alloc_mut &&
                            same_node(a_.src_of(*local), a_.src_of(at))};
        if (!declares && p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
        auto loans{value_for(at, rhs, *p->type)};
        keep_allocator(*p, loans);
        touch_parts(at, rhs);
        use_way(at, *p);
        if (!declares) { touch(at, *p, true); }

        // Giving a union a new value leaves nothing for a borrow of its payload to see
        if (!p->raw) {
            // What is written through a borrow of the payload is the payload, not the union
            const auto inside{[&](const loan& l) {
                return std::ranges::any_of(p->via, [&](const loan_set& by) {
                    return std::ranges::any_of(by, [&](u32 id) {
                        const auto& of{loans_[id]};
                        return of.payload == l.payload && l.payload && of.of.root == l.of.root &&
                               of.of.path.size() >= *l.payload && l.of.path.size() >= *l.payload &&
                               std::ranges::equal(gsl::span{of.of.path}.first(*l.payload),
                                                  gsl::span{l.of.path}.first(*l.payload));
                    });
                });
            }};
            end_loans({ending_kind::REPLACED, at}, [&](const loan& l) {
                return l.payload && !inside(l) &&
                       std::ranges::any_of(p->bases, [&](const place_base& base) {
                           return base.root == l.of.root && base.path.size() <= *l.payload &&
                                  lies_in(l.of.path, base.path);
                       });
            });
        }
        // What was there is dropped, with all it held
        if (!declares && types::needs_drop(a_.comp_.ctx().drop_types, *p->type)) {
            invalidate(at, *p, ending_kind::OVERWRITTEN);
        }
        for (usize i{0}; i < loans.size() && i < p->owned.size(); ++i) {
            if (!p->owned[i]) { continue; }
            check_given(p->owned[i]->of, loans[i], p->bases.front().root);
            if (p->owned[i]->of == memory::OWNED) { loans[i] = sources_in(loans[i]); }
        }
        check_kept(at, *p, loans);
        check_captured(at, *p, loans);
        const auto parts{parts_in(rhs)};
        replace_at(*p, loans, parts, rhs);
        write(*p, loans);
        place_parts(*p, parts);
        note_stored(*p, loans);
        const bool whole{!p->through && !p->raw && p->bases.size() == 1 &&
                         p->bases.front().path.empty()};
        note_replaced(p->bases);
        for (const auto& base : p->bases) {
            const auto root{base.root};
            if (whole && !lost_verdicts_.contains(root)) {
                set_verdict(root, verdict_of(rhs));
            } else {
                state_.verdicts.erase(root);
            }
        }
    }

    // Notes that what a parameter held and this body freed is given another value
    auto note_replaced(gsl::span<const place_base> bases) -> void {
        for (const auto& one : own_borrows_.released) {
            const bool stored{std::ranges::any_of(bases, [&](const place_base& base) {
                return base.root == sig_->params[one.param].inst &&
                       std::ranges::contains(base.slots, stdx::option<u32>{one.slot});
            })};
            if (stored) { std::erase(state_.dangling, dangling_key(one)); }
        }
    }
    [[nodiscard]] static auto dangling_key(const body_borrows::held& one) -> u32 {
        return (one.param << 8U) | one.slot;
    }

    // Has what `borrow` lends hold other memory where a call freed `ids` and stored something else
    auto replace_freed(slot_loans& borrow, u32 slot, const loan_set& ids) -> void {
        if (borrow.front().size() != 1 || slot == 0 || slot >= borrow.size()) { return; }
        const auto of{loans_[borrow.front().front()].of};
        const auto held{held_mut(of.root)};
        const auto at{slot - 1 < of.slots.size() ? of.slots[slot - 1] : stdx::none};
        if (!held || !at || *at >= held->size()) { return; }
        for (const auto id : ids) {
            if (std::erase((*held)[*at], id) == 0) { continue; }
            const auto [known,
                        fresh]{replacements_.try_emplace(id, static_cast<u32>(loans_.size()))};
            if (fresh) {
                auto copy{loans_[id]};
                // Freeing what was there where the call failed ends this too
                copy.part_of.emplace(stands_for(id));
                loans_.emplace_back(std::move(copy));
                twin_of_.try_emplace(known->second, stands_for(id));
            }
            state_.ended.erase(known->second);
            add_loans((*held)[*at], {known->second});
            // The call may keep what it was given, which is the same by then
            if (std::erase(borrow[slot], id) != 0) { add_loans(borrow[slot], {known->second}); }
        }
    }

    // One kept for the memory its value owns stands for memory taken from it
    auto keep_allocator(const lent_place& p, slot_loans& loans) -> void {
        const auto slots{regions_.slots_of(*p.type)};
        for (usize s{0}; s < slots.size() && s < loans.size(); ++s) {
            const bool kept{slots[s].allocates &&
                            std::ranges::any_of(p.bases, [&](const place_base& base) {
                                const auto slot{s < base.slots.size() ? base.slots[s] : stdx::none};
                                const auto type{type_of(inst_ref(base.root))};
                                const auto own{slot && type ? regions_.slots_of(*type)
                                                            : std::vector<comp::region_slot>{}};
                                return slot && *slot < own.size() &&
                                       own[*slot].what == comp::region_slot::kind::ORIGIN;
                            })};
            if (kept) { add_loans(loans[s], allocation(now_, static_cast<u32>(s), loans[s])); }
        }
    }

    // The only variant of the union at `p` holding a `held`, none when there are several
    [[nodiscard]] auto variant_held(const lent_place& p, stdx::option<const types::type&> held)
        -> stdx::option<lent_place> {
        const auto                     un{p.type->get_data().as_opt<types::union_t>()};
        stdx::option<std::string_view> only;
        for (usize i{0}; held && i < un->fields.size(); ++i) {
            if (!un->fields[i] || !types::is_same_unqualified(*un->fields[i], *held)) { continue; }
            if (only) { return stdx::none; }
            only.emplace(un->field_names[i]);
        }
        return only ? field_of(p, *only) : stdx::none;
    }

    auto bind(inst_id inst) -> void {
        auto rec{a_.record(inst)};
        rec.skip_str();
        const auto slot{rec.u32_field()};
        const auto how{static_cast<modifier>(rec.u32_field())};
        if (captured_from_.empty()) { return hold(inst, {}); }
        const auto& source{captured_from_.back()};
        const auto  from{slot < source.from.size() ? source.from[slot] : source.from.front()};
        const auto  type{type_of(inst_ref(inst))};
        if (type && !source.patterns.empty()) {
            if (auto held{matched(inst, source, slot, how, *type)}) {
                return hold(inst, std::move(*held));
            }
        }
        auto p{place_of(from)};
        if (!p || !type) { return hold(inst, {}); }

        if (source.iterates) {
            if (slot < source.items.size() && source.items[slot]) {
                p = viewed_place(*source.items[slot], std::move(p));
            }
            // An item an iterator gives may borrow whatever the iterator does
            if (auto element{element_of(*p)}) {
                p = std::move(element);
            } else {
                if (const auto each{values_of_pack(*p, *type)}) { return hold(inst, *each); }
                const auto item{slot < source.items.size() ? source.items[slot] : stdx::none};
                auto       given{item ? item_from(*item, *p) : stdx::none};
                return hold(inst,
                            given ? std::move(*given)
                                  : slot_loans(slot_count(*type), all_of(loans_at(*p))));
            }
        } else {
            if (p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
            const auto un{p->type->get_data().as_opt<types::union_t>()};
            if (un && !un->is_untagged) {
                if (auto variant{variant_held(*p,
                                              borrows(how)
                                                  ? types::pointee_of(*type)
                                                  : stdx::option<const types::type&>{*type})}) {
                    p = std::move(variant);
                } else {
                    // Which variant it is isn't known, so it may hold what any of them does
                    if (!borrows(how)) {
                        return hold(inst, slot_loans(slot_count(*type), all_of(loans_at(*p))));
                    }
                    p->payload = p->bases.front().path.size();
                    for (auto& base : p->bases) {
                        base.path.emplace_back(ELEMENT);
                        base.within = true;
                    }
                }
            }
        }
        if (!borrows(how)) { return hold(inst, loans_at(*p)); }
        hold(inst, bound_borrow(inst, *p, *type, source.iterates));
    }

    // What binding a borrow of `p` as a `type` holds, one of its own in each turn that `iterates`
    [[nodiscard]] auto
    bound_borrow(inst_id inst, const lent_place& p, const types::type& type, bool iterates)
        -> slot_loans {
        const auto reached{types::pointee_of(type)};
        auto       held{borrowed(inst, p)};
        // Each turn's item is another one
        if (iterates && !held.front().empty()) {
            slot_loans item{std::move(held.front())};
            split(inst, item);
            held.front() = std::move(item.front());
        }
        // The payload's own slots come after the borrow of it
        auto inner{adapt({held.begin() + 1, held.end()}, reached ? slot_count(*reached) : 0)};
        inner.insert(inner.begin(), std::move(held.front()));
        return inner;
    }

    // What an entry written as `name` stands for, or the one at `index` of a tuple without one
    [[nodiscard]] auto entry_name(std::string_view name, u32 index) -> std::string_view {
        return name.empty() ? a_.comp_.lasting_name(fmt::format("{}", index)) : name;
    }

    // Adds where in what is matched each pattern under `at` binds the capture `slot`
    auto add_paths(ref at, u32 slot, const place_path& path, std::vector<place_path>& out) -> void {
        const auto inst{as_inst(at)};
        if (!inst) { return; }
        const auto with{[&](std::string_view name) {
            auto inner{path};
            inner.emplace_back(name);
            return inner;
        }};
        switch (mod_.tag_of(*inst)) {
        case tag::pat_capture: {
            auto rec{a_.record(*inst)};
            rec.skip_str();
            if (rec.u32_field() == slot) { out.emplace_back(path); }
            rec.skip_u32();
            if (const auto inner{rec.ref_field()}) { add_paths(*inner, slot, path, out); }
            return;
        }
        case tag::pat_bound:
            add_paths(mod_.data_of(*inst).bin.lhs, slot, path, out);
            return add_paths(mod_.data_of(*inst).bin.rhs, slot, path, out);
        case tag::pat_deref: return add_paths(mod_.data_of(*inst).un.operand, slot, path, out);
        case tag::pat_call:  {
            auto       rec{a_.record(*inst)};
            const auto callee{rec.body_field()};
            const auto named{callee.empty() ? stdx::none
                                            : as_inst(mod_.data_of(callee.back()).un.operand)};
            const bool known{named && mod_.tag_of(*named) == tag::implicit_access};
            const auto name{known ? mod_.string(mod_.data_of(*named).str) : ELEMENT};
            for (const auto arg : rec.refs_field()) { add_paths(arg, slot, with(name), out); }
            return;
        }
        case tag::pat_init: {
            auto rec{a_.record(*inst)};
            rec.skip_body();
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                const auto name{entry_name(rec.str_field(), i)};
                if (const auto inner{rec.ref_field()}) { add_paths(*inner, slot, with(name), out); }
            }
            return;
        }
        default: return;
        }
    }

    // What the capture `slot` of a `match` arm holds, by where its patterns say it is
    [[nodiscard]] auto matched(inst_id               inst,
                               const capture_source& source,
                               u32                   slot,
                               modifier              how,
                               const types::type&    type) -> stdx::option<slot_loans> {
        std::vector<place_path> paths;
        for (const auto pattern : source.patterns) { add_paths(pattern, slot, {}, paths); }
        const auto  pointee{borrows(how) ? types::pointee_of(type) : stdx::none};
        const auto& wanted{pointee ? *pointee : type};
        slot_loans  out(slot_count(type));
        for (const auto& path : paths) {
            // Of several values, the pattern's first step is which one
            const auto which{std::ranges::find(source.names, path.empty() ? "" : path.front())};
            const bool several{!source.names.empty()};
            if (several && which == source.names.end()) { return stdx::none; }
            const auto index{several ? static_cast<usize>(which - source.names.begin()) : 0UZ};
            auto       p{place_of(source.from[index])};
            for (const auto step : path | std::views::drop(several ? 1 : 0)) {
                if (p && p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
                if (p) { p = field_of(std::move(*p), step); }
            }
            if (p && p->type->get_kind() == types::type_kind::REFERENCE &&
                wanted.get_kind() != types::type_kind::REFERENCE) {
                deref(*p);
            }
            if (!p || !types::is_same_unqualified(*p->type, wanted)) { return stdx::none; }
            const auto held{borrows(how) ? bound_borrow(inst, *p, type, false) : loans_at(*p)};
            for (usize s{0}; s < out.size() && s < held.size(); ++s) { add_loans(out[s], held[s]); }
        }
        return paths.empty() ? stdx::none : stdx::option<slot_loans>{std::move(out)};
    }

    // What the values of the pack at `p` hold that a loop may bind as a `type`, slot by slot
    [[nodiscard]] auto values_of_pack(const lent_place& p, const types::type& type)
        -> stdx::option<slot_loans> {
        const auto tuple{types::tuple_of(*p.type)};
        if (!tuple) { return stdx::none; }
        slot_loans out(slot_count(type));
        for (const auto name : tuple->field_names) {
            const auto value{field_of(p, name)};
            if (!value || slot_count(*value->type) != out.size()) { continue; }
            const auto held{loans_at(*value)};
            for (usize s{0}; s < out.size(); ++s) { add_loans(out[s], held[s]); }
        }
        return out;
    }

    auto capture(inst_id inst) -> void {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        const auto made{type_of(inst_ref(inst))};
        const auto closure{made ? closure_in(*made) : stdx::none};
        slot_loans out;
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto captured{*rec.ref_field()};
            const auto how{rec.u32_field()};
            const auto name{rec.str_field()};
            const auto p{place_of(captured)};
            if (!p) { continue; }
            // A generic that captures is borrowed to be called, which only the closure's type says
            const bool called{
                closure && std::ranges::any_of(closure->captures, [&](const auto& capture) {
                    return capture.name == name && capture.captured_type->is_generic_value() &&
                           capture.mode == types::capture_mode::MUT_REF;
                })};
            const bool lent{called || (how & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED)) != 0};
            const bool writes{(how & flags::CAPTURE_BY_REF) != 0};
            touch(inst, *p, writes);
            const auto loans{lent ? borrowed(inst, *p, i) : use_place_value(inst, *p)};
            if (lent && !writes) { read_only(inst, loans.front()); }
            if (lent && writes) { lose_verdicts(*p); }
            out.insert(out.end(), loans.begin(), loans.end());
        }
        make(inst, std::move(out));
    }

    // The parts of a literal, each used where it is written
    [[nodiscard]] auto parts_of(inst_id init) -> shape {
        shape out;
        for (const auto& [name, value] : analysis::fields_given(mod_, init)) {
            DISCARD(use_value(init, value));
            out.fields.emplace_back(name, shape_of(value));
        }
        return out;
    }

    // What `r` carries once it is a `type`, which a `.{ ... }` with no type of its own becomes
    [[nodiscard]] auto value_for(inst_id at, ref r, const types::type& type) -> slot_loans {
        // One read before the drops on the way to a `ret` isn't read again there
        if (mod_.tag_of(at) == tag::ret && a_.read_results_.contains(at)) { return read_result_; }
        DISCARD(use_value(at, r));
        if (auto read{read_through(at, r, type)}) { return std::move(*read); }
        return laid_out(shape_of(r), type);
    }
    // What `r` refers to carries, where giving it as a `type` copies that out of the reference
    [[nodiscard]] auto read_through(inst_id at, ref r, const types::type& type)
        -> stdx::option<slot_loans> {
        const auto from{type_of(r)};
        const auto reached{from ? from->get_data().as_opt<types::reference>() : stdx::none};
        if (!reached || reached->underlying.get_kind() != type.get_kind() ||
            slot_count(reached->underlying) != slot_count(type)) {
            return stdx::none;
        }
        auto p{place_of(r)};
        if (!p) { return stdx::none; }
        deref(*p);
        touch(at, *p, false);
        return use_place_value(at, *p);
    }

    auto init_struct(inst_id inst, tag t) -> void {
        const auto type{type_of(inst_ref(inst))};
        auto       given{parts_of(inst)};
        if (!type) {
            // Laid out where its type is known
            made_.insert_or_assign(inst, slot_loans{all_within(given)});
            shapes_.insert_or_assign(inst, std::move(given));
            return;
        }
        if (const auto array{type->get_data().as_opt<types::array>()}) {
            slot_loans items(slot_count(*type));
            for (const auto& [name, value] : given.fields) {
                const auto laid{laid_out(value, array->underlying)};
                for (usize i{0}; i < items.size() && i < laid.size(); ++i) {
                    add_loans(items[i], laid[i]);
                }
            }
            made_.insert_or_assign(inst, std::move(items));
            return;
        }
        if (t == tag::with_init) { given.loans = use_value(inst, *a_.record(inst).ref_field()); }
        made_.insert_or_assign(inst, laid_out(given, *type));
    }

    // Whether `r` is a type rather than a value of one
    [[nodiscard]] auto names_type(ref r) const -> bool {
        const auto inst{as_inst(r)};
        const auto value{inst ? a_.values_.find(*inst) : a_.values_.end()};
        const auto known{value == a_.values_.end() ? stdx::none : a_.comptime_value(value->second)};
        return known && a_.comp_.constants().is_type(*known);
    }

    // One argument of a call, borrowed first where its parameter takes a reference to it
    struct argument {
        slot_loans               loans;
        stdx::option<lent_place> at{};
        stdx::option<source>     written{};
    };

    [[nodiscard]] auto argument_of(
        inst_id call, ref r, u32 index, bool lent, bool by_value = false, bool reads = false)
        -> argument {
        auto p{place_of(r)};
        // A method taking `self` by value reads it through a reference
        if (by_value && p && p->type->get_kind() == types::type_kind::REFERENCE) {
            deref(*p);
            touch(call, *p, false);
            return {.loans = use_place_value(call, *p), .at = p};
        }
        if (!lent || !p || p->type->get_kind() == types::type_kind::REFERENCE) {
            // The call may use whatever it is given a reference or a slice of
            if (p && p->type->get_kind() == types::type_kind::REFERENCE) {
                auto       reached{*p};
                const bool writes{!p->type->is_constant()};
                deref(reached);
                touch(call, reached, writes);
            } else if (p && p->type->get_kind() == types::type_kind::SLICE) {
                const bool writes{!p->type->is_constant()};
                if (const auto element{element_of(*p)}) { touch(call, *element, writes); }
            }
            // What a view gives is copied from, and isn't what the copy holds
            return {.loans = by_value && p ? use_place_value(call, *p) : use_value(call, r),
                    .at    = p};
        }
        // `p.method()` lends what the pointer points to
        if (index == 0 && p->type->get_kind() == types::type_kind::POINTER) { deref(*p); }
        touch(call, *p, !reads);
        if (!reads) { lose_verdicts(*p); }
        auto loans{borrowed(call, *p, index)};
        if (reads) { read_only(call, loans.front()); }
        // The call may read whatever it is lent
        use(call, loans);
        return {.loans = std::move(loans), .at = p};
    }

    // Each value of the tuple or pack `r`, as an argument of the call at `call` that spreads it
    [[nodiscard]] auto spread_out(inst_id call, ref r)
        -> std::vector<std::pair<gsl::not_null<const types::type*>, argument>> {
        std::vector<std::pair<gsl::not_null<const types::type*>, argument>> out;
        auto       whole{use_value(call, r)};
        const auto type{type_of(r)};
        const auto tuple{type ? types::tuple_of(*type) : stdx::none};
        const auto from{place_of(r)};
        usize      first{0};
        for (usize i{0}; tuple && i < tuple->fields.size(); ++i) {
            const auto& field{*tuple->fields[i]};
            const auto  count{slot_count(field)};
            auto        at{from ? field_of(*from, tuple->field_names[i]) : stdx::none};
            slot_loans  loans(count);
            if (at) {
                loans = loans_at(*at);
            } else {
                for (usize s{0}; s < count && first + s < whole.size(); ++s) {
                    loans[s] = whole[first + s];
                }
            }
            first += count;
            // The call may use what it is given a reference or a slice of
            const auto kind{field.get_kind()};
            if (at && kind == types::type_kind::REFERENCE) {
                auto reached{*at};
                deref(reached);
                touch(call, reached, !field.is_constant());
            } else if (at && kind == types::type_kind::SLICE) {
                if (const auto element{element_of(*at)}) {
                    touch(call, *element, !field.is_constant());
                }
            }
            out.emplace_back(&field, argument{.loans = std::move(loans), .at = std::move(at)});
        }
        return out;
    }

    // How many parameters `fn` has before its pack, its receiver among them
    [[nodiscard]] static auto fixed_params(const instance& fn) -> usize {
        const auto count{counted_arguments(*fn.owner->uir, fn.func)};
        return count.most + (fn.self_modifier ? 1 : 0);
    }

    // Gives each argument that `helper` fills in what those its default reads borrow
    auto add_defaults(inst_id                        call,
                      const instance&                helper,
                      const comp::signature_regions& sig,
                      std::vector<argument>&         args) -> void {
        const auto given{args.size()};
        const auto read{given < sig.params.size() ? comp::default_args::reads(helper)
                                                  : std::vector<std::vector<usize>>{}};
        while (args.size() < sig.params.size()) {
            const auto i{args.size()};
            argument   filled;
            if (i < read.size()) {
                loan_set all;
                for (const auto from : read[i]) {
                    // An earlier default was filled in by now too
                    if (from < i) { add_loans(all, all_of(args[from].loans)); }
                }
                // What the default made is dropped as the call returns
                if (i < helper.fills->borrows_own.size() && helper.fills->borrows_own[i] &&
                    !sig.params[i].slots.empty()) {
                    add_loans(all, lend_temporary(call, call));
                    ends_with_call_.insert(call);
                }
                filled.loans.assign(sig.params[i].slots.size(), all);
            }
            args.emplace_back(std::move(filled));
        }
    }

    // Whether the receiver of `call` was copied before its arguments ran
    [[nodiscard]] auto is_copied(inst_id call) const -> bool {
        const auto how{a_.receiver_uses_.find(call)};
        return a_.early_receivers_.contains(call) && how != a_.receiver_uses_.end() &&
               how->second == modifier::VALUE;
    }

    // Reads the receiver of `call` where it was copied, which its value waits from
    auto read_receiver(inst_id call) -> void {
        if (!is_copied(call)) { return; }
        auto copy{argument_of(call, *a_.record(call).ref_field(), 0, false, true)};
        state_.held.insert_or_assign(call, copy.loans);
        waiting_.emplace_back(call, open_.size());
        copied_.insert_or_assign(call, std::move(copy));
    }

    // Finds where each value made in `body` is used last, by what `open` lists of each body around
    auto note_uses(gsl::span<const inst_id>                                        body,
                   ankerl::unordered_dense::map<inst_id, std::pair<usize, usize>>& made,
                   std::vector<std::pair<inst_id, usize>>&                         open) -> void {
        const auto depth{open.size()};
        open.emplace_back(inst_id{}, 0UZ);
        // How many instructions so far may end a borrow
        usize ran{0};
        for (const auto inst : body) {
            const auto t{mod_.tag_of(inst)};
            open[depth] = {inst, ran};
            if (is_nested(t)) { continue; }
            const bool drops{t == tag::drops || t == tag::drop_temps || t == tag::discard};
            bool       nests{false};
            each_operand(
                inst,
                [&](ref r) {
                    const auto from{as_inst(r)};
                    const auto at{from && !drops ? made.find(*from) : made.end()};
                    if (at == made.end()) { return; }
                    const auto [in, before]{at->second};
                    const auto [user, now]{open[in]};
                    // One in a body around is used by whatever holds this one
                    if (now == before && in == depth) { return; }
                    last_uses_.insert_or_assign(*from, user);
                    if (in == depth) {
                        used_inside_.erase(*from);
                    } else {
                        used_inside_.insert(*from);
                    }
                },
                [&](gsl::span<const inst_id> nested) {
                    nests = true;
                    note_uses(nested, made, open);
                });
            // Indexing a type may run its `view`, which may change what it lends
            const bool runs{a_.viewed_.contains(inst) || a_.operator_calls_.contains(inst)};
            if (nests || may_end(t) || runs) { ++ran; }
            made.insert_or_assign(inst, std::pair{depth, ran});
        }
        open.pop_back();
    }
    [[nodiscard]] static constexpr auto may_end(tag t) noexcept -> bool {
        switch (t) {
        case tag::call:
        case tag::field_call:
        case tag::await_future:
        case tag::store:
        case tag::move:
        case tag::builtin:
        case tag::drops:
        case tag::drop_temps:   return true;
        default:                return false;
        }
    }

    // What the address of the place `inst` names goes through, or none where it is only read
    [[nodiscard]] auto way_to(inst_id inst, tag t, inst_id user) -> stdx::option<loan_set> {
        const bool reads{t == tag::load || t == tag::field_val || t == tag::elem_val ||
                         (t == tag::deref && !mod_.data_of(inst).un.aux)};
        if (reads && !a_.borrowed_args_.contains(analyzer::borrowed_key(user, inst_ref(inst)))) {
            return stdx::none;
        }
        if (!reads && t != tag::field_ptr && t != tag::elem_ptr && t != tag::deref) {
            return stdx::none;
        }
        const auto p{place_of(inst_ref(inst))};
        if (!p) { return stdx::none; }
        auto way{lend(*p, inst, 0)};
        for (const auto& borrow : p->via) { add_loans(way, borrow); }
        return way;
    }

    // Has what `inst` made count as held until its last use, as what runs until then may end it
    auto wait_for_use(inst_id inst, tag t) -> void {
        const auto last{last_uses_.find(inst)};
        if (last == last_uses_.end() || is_local(t)) { return; }
        // A receiver that was copied is no longer read where it was
        if (is_copied(last->second) && a_.record(last->second).ref_field() == inst_ref(inst)) {
            return;
        }
        const auto way{way_to(inst, t, last->second)};
        const auto made{made_.find(inst)};
        auto       held{way ? slot_loans{*way} : made != made_.end() ? made->second : slot_loans{}};
        if (all_of(held).empty()) { return; }
        state_.held.insert_or_assign(inst, std::move(held));
        waiting_.emplace_back(inst, open_.size());
        if (way) { ways_.insert(inst); }
        auto& ending{ends_waiting_[last->second]};
        if (!std::ranges::contains(ending, inst)) { ending.emplace_back(inst); }
    }

    // Stops holding what `inst` is the last to use, and uses each place it goes to
    auto use_waiting(inst_id inst, bool after = false) -> void {
        const auto finish{[&](inst_id value) -> stdx::option<slot_loans> {
            const auto held{state_.held.find(value)};
            if (held == state_.held.end()) { return stdx::none; }
            auto loans{std::move(held->second)};
            state_.held.erase(value);
            std::erase_if(waiting_, [&](const auto& one) { return one.first == value; });
            return loans;
        }};
        if (!after && is_copied(inst)) {
            if (const auto loans{finish(inst)}) { use(inst, *loans); }
        }
        const auto ending{ends_waiting_.find(inst)};
        if (ending == ends_waiting_.end()) { return; }
        for (const auto value : ending->second) {
            if (used_inside_.contains(value) != after) { continue; }
            auto loans{finish(value)};
            if (!loans) { continue; }
            if (ways_.contains(value)) {
                use(inst, *loans);
            } else {
                made_.insert_or_assign(value, std::move(*loans));
            }
        }
    }

    auto call(inst_id inst, bool method) -> void {
        const auto outer{std::exchange(ran_, {})};
        state_.placed.erase(inst);
        make_call(inst, method);
        if (ends_with_call_.contains(inst)) {
            end_loans({ending_kind::DROPPED, inst},
                      [&](const loan& l) { return !l.through && l.of.root == inst; });
        }
        place_payload(inst, method);
        const auto ran{std::exchange(ran_, outer)};
        const auto type{type_of(inst_ref(inst))};
        // What only passes a frame on gives nothing of it yet
        if (ran.empty() || (type && holds_frame(*type))) { return; }
        if (const auto made{made_.find(inst)}; made != made_.end()) {
            for (const auto which : ran) {
                add_given(made->second, led_by(inst, deferred_[which], false));
            }
        }
    }

    // What a call names: the function or the receiver, the arguments, and whether any is a pack
    struct parts_of_call {
        ref              callee;
        std::vector<ref> args;
        bool             packed{false};
        // Which of `args` are spread, where any is
        std::vector<bool> spread{};
    };

    // Where the function called at `inst` is, which may be in a field of `callee`
    [[nodiscard]] auto callee_place(inst_id inst, ref callee, bool in_field)
        -> stdx::option<lent_place> {
        auto at{place_of(callee)};
        if (in_field && at) {
            auto rec{a_.record(inst)};
            rec.skip_ref();
            at = field_of(std::move(*at), rec.str_field());
        }
        // One called through a reference is where that leads
        while (at && at->type->get_kind() == types::type_kind::REFERENCE) { deref(*at); }
        return at;
    }

    // Whether a function given a `type` gives back only what that led to, never changed or remade
    [[nodiscard]] static auto keeps_inside(const types::type& type) -> bool {
        const auto pointee{borrowed_by(type)};
        if (!pointee || !type.is_constant() || types::holds_mutable_field(*pointee)) {
            return false;
        }
        std::vector<gsl::not_null<const types::type*>>                  pending{pointee.raw()};
        ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
        for (bool first{true}; !pending.empty(); first = false) {
            const auto at{pending.back()};
            pending.pop_back();
            if (!first && types::is_same_unqualified(*at, *pointee)) { return false; }
            if (!seen.insert(at).second) { continue; }
            const auto kind{at->get_kind()};
            if (kind == types::type_kind::DYN || kind == types::type_kind::FUNCTION ||
                kind == types::type_kind::CLOSURE || kind == types::type_kind::FRAME) {
                return false;
            }
            const auto& data{at->get_data()};
            if (const auto inner{borrowed_by(*at)}) { pending.emplace_back(inner.raw()); }
            if (const auto array{data.as_opt<types::array>()}) {
                pending.emplace_back(&array->underlying);
            }
            const auto st{data.as_opt<types::struct_t>()};
            const auto un{data.as_opt<types::union_t>()};
            for (const auto field : st ? st->fields : un ? un->fields : decltype(st->fields){}) {
                if (field) { pending.emplace_back(field.get()); }
            }
        }
        return true;
    }
    // What a reference or a slice borrows
    [[nodiscard]] static auto borrowed_by(const types::type& type)
        -> stdx::option<const types::type&> {
        const auto& data{type.get_data()};
        if (const auto slice{data.as_opt<types::slice>()}) { return slice->underlying; }
        if (const auto ref{data.as_opt<types::reference>()}) { return ref->underlying; }
        return stdx::none;
    }

    // Whether the call at `inst` is of what a field holds, and not of a method
    [[nodiscard]] auto calls_field(inst_id inst) const -> bool {
        return mod_.tag_of(inst) == tag::field_call && !a_.receiver_uses_.contains(inst);
    }

    // The type of what the call at `inst` runs, and the loans that has in each of its slots
    struct called_value {
        stdx::option<const types::type&> type{};
        slot_loans                       loans{};
    };
    [[nodiscard]] auto closure_called(inst_id inst, ref callee) -> called_value {
        const auto held{calls_field(inst) ? callee_place(inst, callee, true) : stdx::none};
        if (held && !held->raw && held->type->get_kind() == types::type_kind::CLOSURE) {
            return {.type = *held->type, .loans = loans_at(*held)};
        }
        return {.type = type_of(callee), .loans = loans_of(callee)};
    }

    // What the function called at `inst` holds, which may be a field of `callee`
    [[nodiscard]] auto callee_loans(inst_id inst, ref callee, bool in_field) -> slot_loans {
        const auto type{type_of(callee)};
        if (in_field || (type && type->get_kind() == types::type_kind::REFERENCE)) {
            const auto at{callee_place(inst, callee, in_field)};
            if (at && !at->raw && !types::pointee_of(*at->type)) { return loans_at(*at); }
        }
        return loans_of(callee);
    }

    // Whether the operator of the compound assignment that `store` ends has changed its left side
    [[nodiscard]] auto is_done_in_place(inst_id store) const -> bool {
        const auto made{as_inst(mod_.data_of(store).bin.rhs)};
        return made && a_.assigned_in_place_.contains(*made);
    }

    [[nodiscard]] auto call_parts(inst_id inst, bool method) -> parts_of_call {
        if (a_.operator_calls_.contains(inst)) {
            const auto& d{mod_.data_of(inst)};
            const auto  t{mod_.tag_of(inst)};
            if (t == tag::neg || t == tag::bit_not) { return {.callee = d.un.operand, .args = {}}; }
            // `a += b` borrows where `a` is, not what was read of it
            if (a_.assigned_in_place_.contains(inst)) {
                return {.callee = *operators{a_}.target_of(inst), .args = {d.bin.rhs}};
            }
            return {.callee = d.bin.lhs, .args = {d.bin.rhs}};
        }
        auto          rec{a_.record(inst)};
        parts_of_call out{.callee = *rec.ref_field(), .args = {}};
        if (method) { rec.skip_str().skip_u32(); }
        rec.skip_ref();
        std::ranges::copy(rec.refs_field(), std::back_inserter(out.args));
        const auto mask{rec.words_field()};
        out.packed = std::ranges::any_of(mask, [](u32 bits) { return bits != 0; });
        out.spread.resize(out.args.size());
        for (usize i{0}; out.packed && i < out.args.size(); ++i) {
            out.spread[i] = (mask[i / 32] & (1U << (i % 32))) != 0;
        }
        return out;
    }

    // Tells where in what `inst` gives each borrow is, where that is the payload of an argument
    auto place_payload(inst_id inst, bool method) -> void {
        const auto type{type_of(inst_ref(inst))};
        const auto made{made_.find(inst)};
        if (!type || type->get_kind() != types::type_kind::STRUCT || made == made_.end() ||
            all_of(made->second).empty()) {
            return;
        }
        const auto       parts{call_parts(inst, method)};
        std::vector<ref> given{parts.callee};
        std::ranges::copy(parts.args, std::back_inserter(given));
        // Only a method of the union itself can't know what its payload is made of
        if (!a_.receiver_uses_.contains(inst)) { return; }
        for (const auto r : given) {
            const auto from{type_of(r)};
            const auto un{from ? from->get_data().as_opt<types::union_t>() : stdx::none};
            if (!un) { continue; }
            for (const auto& [id, path] : parts_in(r)) {
                const auto index{index_of(un->field_names, path.front())};
                const bool same{index && un->fields[*index] &&
                                types::is_same_unqualified(*un->fields[*index], *type)};
                if (!same || path.size() < 2) { continue; }
                for (u32 slot{0}; slot < made->second.size(); ++slot) {
                    if (!std::ranges::binary_search(made->second[slot], id)) { continue; }
                    place_loan(state_, inst, {.slot = slot, .id = id, .field = past(path, 1)});
                }
            }
        }
    }

    auto make_call(inst_id inst, bool method) -> void {
        outcomes_ = {};
        auto [callee, written, packed, spread]{call_parts(inst, method)};
        spread.resize(written.size());
        // An argument left out has a place among the parameters, and nothing to borrow
        const auto left{a_.left_out_.find(inst)};
        const auto [omitted,
                    before]{left == a_.left_out_.end() ? std::pair{0UZ, 0UZ} : left->second};
        const auto omit_after{[&](usize place) {
            written.insert(written.begin() + static_cast<isize>(place),
                           omitted,
                           to_ref(well_known::type_type));
            spread.insert(spread.begin() + static_cast<isize>(place), omitted, false);
        }};

        const auto target{a_.callees_.find(inst)};
        // A call leaving defaults off is one of the function its helper calls
        const auto called{target == a_.callees_.end() ? stdx::option<instance&>{}
                          : target->second->wraps ? stdx::option<instance&>{*target->second->wraps}
                                                  : stdx::option<instance&>{*target->second}};
        const auto fn{called.transform([](instance& to) -> const instance& { return to; })};
        // A call through `dyn` or a bound goes by what the interface says
        stdx::option<comp::signature_regions> required;
        if (const auto method_of{a_.required_calls_.find(inst)};
            !fn && method_of != a_.required_calls_.end()) {
            const auto& by{method_of->second};
            required.emplace(regions_.signature_of(comp::written_signature{
                .owner     = by.owner,
                .func      = by.func,
                .params    = by.params,
                .result    = by.result,
                .self_type = *by.self_type,
                .required  = true,
            }));
        }
        const auto sig{called     ? signature_for(*called)
                       : required ? stdx::option<const comp::signature_regions&>{*required}
                                  : stdx::none};

        const auto            takes{sig ? std::vector<gsl::not_null<const types::type*>>{}
                                        : params_of(callee)};
        std::vector<argument> args;
        const auto            receiver{a_.receiver_uses_.find(inst)};
        const bool            has_receiver{method && receiver != a_.receiver_uses_.end()};
        const auto            add_receiver{[&](ref object) {
            if (const auto copy{copied_.find(inst)}; copy != copied_.end()) {
                args.emplace_back(copy->second);
                return;
            }
            const auto how{receiver->second};
            args.emplace_back(argument_of(
                inst, object, 0, borrows(how), how == modifier::VALUE, how == modifier::REF));
            // One without an address of its own was lent as a copy, which ends with the function
            const auto from{as_inst(object)};
            const bool copied{a_.copied_receivers_.contains(inst)};
            if (copied && from && !args.back().loans.empty()) {
                args.back().loans.front() = lend_copy(inst, *from);
            }
        }};
        // `Clone.clone(x)` names the method's type, and lists its receiver first
        const bool listed{has_receiver && names_type(callee) && !written.empty()};
        omit_after((listed ? 1 : 0) + before);
        if (has_receiver) {
            add_receiver(listed ? written.front() : callee);
        } else {
            use(inst, loans_of(callee));
        }
        usize position{listed ? 1UZ : 0UZ};
        // What a tuple or a pack is spread into are arguments that nothing written names
        std::vector<ref> named(written.begin(), written.begin() + static_cast<isize>(position));
        std::vector<std::pair<gsl::not_null<const types::type*>, slot_loans>> parts;
        packed = packed && listed && spread.front();
        for (const auto arg : gsl::span{written}.subspan(position)) {
            if (!packed && spread[position]) {
                const auto place{position++};
                const bool counted{place >= before + (listed ? 1UZ : 0UZ)};
                for (auto& [type, given] : spread_out(inst, arg)) {
                    given.written = a_.arg_src(a_.src_of(inst), counted ? place - omitted : place);
                    parts.emplace_back(type, given.loans);
                    args.emplace_back(std::move(given));
                    named.emplace_back(to_ref(well_known::type_type));
                }
                continue;
            }
            named.emplace_back(arg);
            const bool lent{a_.borrowed_args_.contains(analyzer::borrowed_key(inst, arg))};
            const auto index{args.size()};
            const bool reads{sig && index < sig->params.size() &&
                             !sig->params[index].slots.empty() &&
                             !sig->params[index].slots.front().is_mutable};
            args.emplace_back(argument_of(inst, arg, static_cast<u32>(index), lent, false, reads));
            const auto place{position++};
            const auto left_at{before + (listed ? 1UZ : 0UZ)};
            if (place < left_at || place >= left_at + omitted) {
                args.back().written =
                    a_.arg_src(a_.src_of(inst), place < left_at ? place : place - omitted);
            }
            // A literal is laid out as the type its parameter has, as what becomes a `dyn Fn` is
            const auto to{sig && index < sig->params.size() ? sig->params[index].type
                          : !sig && index < takes.size()
                              ? stdx::option<const types::type&>{*takes[index]}
                              : stdx::none};
            if (to && as_inst(arg) && (shapes_.contains(*as_inst(arg)) || is_erased_fn(*to))) {
                args.back().loans = laid_out(shape_of(arg), *to);
            }
        }

        if (const auto run{closure_called(inst, callee)}; run.type) {
            // What its body goes on lending is lent only once it was called
            touch_captured(inst, *run.type, run.loans);
            run_closure(inst, *run.type, run.loans, false);
        }
        written = std::move(named);
        for (const auto arg : written) {
            if (const auto type{type_of(arg)}) { run_closure(inst, *type, loans_of(arg), true); }
        }
        for (const auto& [type, loans] : parts) { run_closure(inst, *type, loans, true); }
        if (called) { end_reached_globals(inst, *called); }
        // The receiver isn't among what is written
        const usize skipped{has_receiver && !listed ? 1UZ : 0UZ};
        const bool  constructs{as_inst(callee) &&
                               mod_.tag_of(*as_inst(callee)) == tag::implicit_access};
        if (!fn && !sig && !constructs) { may_change(inst, type_of(callee), args); }
        run_later(inst, args);
        if (!called || !called->generator) { run_frames(inst, callee, args); }
        // A default passed as it is borrows nothing, and keeps the place of its parameter
        if (called && sig && !packed && called.get() == target_of(inst)) {
            const auto fixed{std::min(fixed_params(*called), sig->params.size())};
            while (args.size() < fixed) {
                args.emplace_back<argument>(
                    {.loans = slot_loans(sig->params[args.size()].slots.size()), .written = {}});
            }
        }
        if (fn && sig && !packed) { gather_packs(*fn, args); }
        // A `dyn`'s defaults are run by a helper, which the interface's signature doesn't show
        if (const auto helper{a_.dyn_helpers_.find(inst)};
            sig && !called && helper != a_.dyn_helpers_.end()) {
            DISCARD(a_.comp_.settle_body(*helper->second));
            add_defaults(inst, *helper->second, *sig, args);
        }
        if (sig && called && called.get() != target_of(inst)) {
            // What its defaults lend shows from its body
            DISCARD(a_.comp_.settle_body(*target->second));
            add_defaults(inst, *target->second, *sig, args);
        }
        // After what ran already, as a frame that this call makes runs later
        if (!constructs) { change_held(inst, callee, called, sig, args, written, skipped); }
        // What a call is given it may use, but for one that hands out what no other has
        if (!sig || !sig->is_disjoint) {
            for (usize i{0}; i < args.size(); ++i) {
                const auto at{i < skipped ? stdx::option<ref>{callee}
                              : i - skipped < written.size()
                                  ? stdx::option<ref>{written[i - skipped]}
                                  : stdx::none};
                const auto type{at ? type_of(*at) : stdx::none};
                const auto of{type ? types::pointee_of(*type) : stdx::none};
                if (!type || !at || !place_of(*at)) { continue; }
                auto held{loans_of(*at)};
                if (of && !held.empty()) { held.erase(held.begin()); }
                touch_held(inst, of ? *of : *type, held);
            }
        }
        if (sig && !packed && args.size() == sig->params.size()) {
            end_marked(inst, *sig, args, called);
        }

        const auto own{as_inst(callee)};
        const bool bounded{a_.fn_ && own && mod_.tag_of(*own) == tag::param &&
                           mod_.tag_of(a_.fn_->func) == tag::func};
        const auto per_call{bounded ? regions_.lent_per_call(*a_.fn_, *own, params_of(callee), true)
                                    : std::vector<lent_argument>{}};
        const auto type{type_of(inst_ref(inst))};
        const auto count{type ? slot_count(*type) : 0};
        {
            std::vector<ref> given;
            if (has_receiver && !listed) { given.emplace_back(callee); }
            given.insert(given.end(), written.begin(), written.end());
            set_verdict(inst, verdict_of_call(inst, callee, packed ? stdx::none : called, given));
        }
        if (!sig || packed || args.size() != sig->params.size()) {
            // Whatever is called, its result can't borrow from more than it was given
            if (as_inst(callee) && mod_.tag_of(*as_inst(callee)) == tag::implicit_access &&
                args.size() == 1) {
                // `.some(x)` holds just what `x` does
                shape given;
                given.fields.emplace_back(mod_.string(mod_.data_of(*as_inst(callee)).str),
                                          shape_of(written.front()));
                if (type) {
                    made_.insert_or_assign(inst, laid_out(given, *type));
                } else {
                    make(inst, std::move(args.front().loans));
                    shapes_.insert_or_assign(inst, std::move(given));
                }
                return;
            }
            loan_set   all{all_of(callee_loans(inst, callee, method && !has_receiver))};
            slot_loans again(count);
            for (usize i{0}; i < args.size(); ++i) {
                const auto at{i < skipped ? stdx::none : stdx::option<ref>{written[i - skipped]}};
                if (const auto given{at ? type_of(*at) : stdx::none}) {
                    add_loans(all, allocations_in(inst, args[i].loans, *given, i));
                }
                // What a shared borrow leads to comes back as it was, where fields could be swapped
                const auto of{at ? type_of(*at) : stdx::none};
                if (type && of && types::is_same_unqualified(*of, *type) && keeps_inside(*type) &&
                    args[i].loans.size() == count) {
                    for (usize s{0}; s < count; ++s) {
                        if (is_lent(per_call, i, s)) { continue; }
                        add_loans(again[s], args[i].loans[s]);
                        add_loans(again[0], args[i].loans[s]);
                    }
                    continue;
                }
                // Lent for this call alone, so only what it holds may come back
                for (usize s{0}; s < args[i].loans.size(); ++s) {
                    if (!is_lent(per_call, i, s)) { add_loans(all, args[i].loans[s]); }
                }
            }
            if (type) {
                for (auto& slot : again) { add_loans(slot, all); }
                made_.insert_or_assign(inst, std::move(again));
            } else {
                make(inst, {all});
                shapes_.insert_or_assign(inst, shape{.loans = {all}, .merged = true});
            }
            return;
        }

        // What a closure captured may come back wherever its signature names no region
        // One held in a field captured what that field does, not all that its owner holds
        auto captured{fn && fn->env ? all_of(callee_loans(inst, callee, method && !has_receiver))
                                    : loan_set{}};
        if (const auto closure{type_of(callee)}; closure && !captured.empty()) {
            add_loans(captured, allocations_in(inst, loans_of(callee), *closure, CAPTURED));
        }
        const auto known{called ? borrows_known(*called) : stdx::none};
        if (fn) { note_given_functions(inst, *fn, *sig, written, skipped); }
        if (known) { keep_in_captures(inst, callee, *sig, *known, args); }
        const bool many{called && !known && !called->generator && says_little(*called, *sig) &&
                        a_.comp_.settle_body(*called)};
        const auto of_many{many ? a_.comp_.borrows_of(*called) : stdx::none};
        auto       result{passed_through(inst,
                                         *sig,
                                         args,
                                         captured,
                                         known,
                                         per_call,
                                         of_many && !of_many->apart ? of_many : stdx::none)};
        if (known && !known->of_captures.empty()) {
            const auto held{callee_place(inst, callee, method && !has_receiver)};
            for (const auto slot : known->of_captures) {
                if (held && slot < result.size()) {
                    add_loans(result[slot], lend(*held, inst, OF_CAPTURES | slot));
                }
            }
        }
        if (called) {
            lead_on(inst, *called, args, callee, result);
            if (called->generator) { defer(inst, *called, *sig, args, callee, result); }
        }
        keep_longer(inst, *sig, args);
        if (sig->is_disjoint) { split(inst, result); }
        if (called && !a_.comp_.borrows_of(*called) && !called->is_literal && may_lend(*sig)) {
            DISCARD(a_.comp_.settle_body(*called));
        }
        const auto body{called && !called->env ? a_.comp_.borrows_of(*called) : stdx::none};
        if (body && (called->is_literal || may_lend(*sig))) {
            lend_from(inst, body_borrows{*body}, false, *sig, args, {});
        }
        if (fn) { lend_crossing(inst, *fn, *sig, written, args, skipped); }
        if (has_receiver && receiver->second == modifier::VALUE) {
            take_back(*sig, args.front());
            const auto& given{args.front().at};
            if (given && types::is_move_only(a_.comp_.ctx().move_only_types, *given->type)) {
                end_moved(inst, *given);
            }
        }
        made_.insert_or_assign(inst, type ? adapt(std::move(result), count) : std::move(result));
    }

    // Gives each slot of what a `@[disjoint]` call gave a part of its own of what it borrows
    auto split(inst_id at, slot_loans& result) -> void {
        for (u32 s{0}; s < result.size(); ++s) {
            loan_set   parts;
            const auto whole{split_in(result[s])};
            for (const auto id : result[s]) {
                const bool held{loans_[id].contents && !loans_[id].piece};
                if (held || std::ranges::binary_search(whole, id)) { continue; }
                const auto part{part_loan(at, s, id, false)};
                // What an earlier turn lent is another part of the same
                if (const auto found{state_.lent.find(part)}; found != state_.lent.end()) {
                    const auto how{found->second};
                    state_.lent.erase(part);
                    state_.lent.insert_or_assign(part_loan(at, s, id, true), how);
                }
                add_loans(parts, {part});
            }
            add_loans(result[s], parts);
        }
    }

    [[nodiscard]] auto part_loan(inst_id at, u32 slot, u32 whole, bool earlier) -> u32 {
        const auto key{std::pair{(u64{std::to_underlying(at)} << 32U) | slot,
                                 (u64{whole} << 2U) | (earlier ? 1U : 0U)}};
        const auto [known, fresh]{part_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            auto part{loans_[whole]};
            part.made    = at;
            part.through = true;
            part.part_of = whole;
            part.region.reset();
            const auto step{a_.comp_.lasting_name(
                fmt::format("#{}.{}{}", std::to_underlying(at), slot, earlier ? "'" : ""))};
            part.of.path.emplace_back(step);
            if (part.piece) { part.piece->path.emplace_back(step); }
            loans_.emplace_back(std::move(part));
        }
        return known->second;
    }

    // Whether `fn` asks that a value of `type` may cross to another thread
    [[nodiscard]] auto crosses(const instance& fn, const types::type& type) -> bool {
        for (auto scope{fn.bounds}; scope; scope = scope->outer) {
            for (const auto& bound : scope->bounds) {
                if (types::is_same_unqualified(*bound.subject, type) &&
                    comp::markers{a_.comp_}.marker_of(types::bound_interface(*bound.iface)) ==
                        stdx::option<comp::marker>{comp::marker::SEND}) {
                    return true;
                }
            }
        }
        return false;
    }

    // What an argument that crosses to another thread borrows is lent to that thread
    auto lend_crossing(inst_id                        inst,
                       const instance&                fn,
                       const comp::signature_regions& sig,
                       gsl::span<const ref>           written,
                       const std::vector<argument>&   args,
                       usize                          skipped) -> void {
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig.params[i]};
            if (!param.type || !crosses(fn, *param.type)) { continue; }

            auto functions{comp::races{a_.comp_}.functions_in(*param.type)};
            if (i >= skipped && i - skipped < written.size()) {
                const auto given{function_at(written[i - skipped])};
                if (given && !std::ranges::contains(functions, gsl::not_null{given.get()})) {
                    functions.emplace_back(given.get());
                }
            }
            comp::races{a_.comp_}.note_crossing(
                a_.u_, args[i].written.value_or(a_.src_of(inst)), std::move(functions));

            const auto laid{lay_argument(args[i].loans, *param.type)};
            const auto by{skipped > 0 && args.front().at
                              ? stdx::option<inst_id>{args.front().at->bases.front().root}
                              : stdx::none};
            const auto slots{regions_.slots_of(*param.type)};
            for (usize s{0}; s < laid.size(); ++s) {
                // Where a value's memory came from is no borrow of it
                if (slots[s].what == comp::region_slot::kind::ORIGIN) { continue; }
                const auto whole{split_in(laid[s])};
                const auto held{regions_.parts_holding(*param.type, s).back().first};
                for (const auto id : laid[s]) {
                    // An allocator says itself whether threads may share it
                    const bool within{loans_[id].contents && !loans_[id].piece};
                    if (within || loans_[id].origin || frames_.contains(id) ||
                        std::ranges::binary_search(whole, id)) {
                        continue;
                    }
                    const bool writes{may_write(*held) && loans_[id].writable};
                    lend_to_thread(inst, id, writes, by);
                }
            }
        }
    }

    auto lend_to_thread(inst_id at, u32 id, bool writes, stdx::option<inst_id> by) -> void {
        const std::vector bases{loans_[id].piece ? *loans_[id].piece : loans_[id].of};
        touch(at, bases, writes);
        // One that only reads leaves a thread that writes as it is
        const auto [known, fresh]{state_.lent.try_emplace(id, lending{at, writes, by})};
        if (!fresh && writes) { known->second = {at, true, by}; }
        add_loans(lent_now_, {id});
    }

    // Uses what a value of `type` borrows, but for a handle, which only says that it does
    auto touch_held(inst_id at, const types::type& type, const slot_loans& loans) -> void {
        if (state_.lent.empty()) { return; }
        const auto slots{regions_.slots_of(type)};
        for (usize s{0}; s < slots.size() && s < loans.size(); ++s) {
            using kind = comp::region_slot::kind;
            const bool used{slots[s].what == kind::BORROW ||
                            (slots[s].what == kind::DECLARED && !slots[s].is_phantom)};
            if (!used || slots[s].allocates) { continue; }
            const auto whole{split_in(loans[s])};
            const bool writes{slots[s].writes};
            for (const auto id : loans[s]) {
                const auto& lent{loans_[id]};
                if ((lent.contents && !lent.piece) || std::ranges::binary_search(whole, id)) {
                    continue;
                }
                const std::vector bases{lent.piece ? *lent.piece : lent.of};
                touch(at, bases, writes && lent.writable);
            }
        }
    }

    // A copy of what hands out parts, as an iterator is, would hand out the same ones again
    auto touch_parts(inst_id at, ref copied) -> void {
        const auto inst{as_inst(copied)};
        const auto type{type_of(copied)};
        if (state_.lent.empty() || !inst || !type) { return; }
        const auto t{mod_.tag_of(*inst)};
        const bool place{is_local(t) || t == tag::load || t == tag::field_val || t == tag::capture};
        if (!place || type->get_kind() != types::type_kind::STRUCT) { return; }
        const auto all{all_of(loans_of(copied))};
        const auto whole{split_in(all)};
        for (const auto& [id, how] : state_.lent) {
            const auto of{loans_[id].part_of};
            if (of && std::ranges::binary_search(all, *of) &&
                !std::ranges::binary_search(whole, *of)) {
                return report_lent(id, at, how);
            }
        }
    }

    // Lends again what the body of a called function left lent to threads
    auto lend_from(inst_id                                              at,
                   const body_borrows&                                  known,
                   bool                                                 is_given,
                   stdx::option<const comp::signature_regions&>         sig,
                   const std::vector<argument>&                         args,
                   const ankerl::unordered_dense::map<u32, slot_loans>& captured) -> void {
        std::map<u32, bool> again; // Ordered for deterministic touching
        for (const auto& [of_capture, index, may_write, by_param] : known.lent) {
            // Whoever calls it waits for the threads of what it gives the function
            if (is_given && by_param) { continue; }
            loan_set ids;
            if (of_capture) {
                const auto found{captured.find(index)};
                if (found != captured.end()) { ids = all_of(found->second); }
            } else if (sig) {
                const auto place{index >> 8U};
                const auto slot{index & 0xFFU};
                if (place < args.size() && place < sig->params.size()) {
                    const auto laid{
                        lay_argument(args[place].loans, sig->params[place].regions.size())};
                    if (slot < laid.size()) { ids = laid[slot]; }
                }
            }
            for (const auto id : ids) {
                // An allocator says itself whether threads may share it
                const bool within{loans_[id].contents && !loans_[id].piece};
                if (within || loans_[id].origin) { continue; }
                auto& writes{again[id]};
                // A body that is handed a value doesn't know that it holds only a `&`
                writes = writes || (may_write && loans_[id].writable);
            }
        }
        const auto by{args.empty() || !args.front().at
                          ? stdx::none
                          : stdx::option<inst_id>{args.front().at->bases.front().root}};
        // Its threads were started one after another, so only what was lent before counts
        for (const auto& [id, writes] : again) {
            const std::vector bases{loans_[id].piece ? *loans_[id].piece : loans_[id].of};
            touch(at, bases, writes);
        }
        for (const auto& [id, writes] : again) {
            state_.lent.insert_or_assign(id, lending{at, writes, by});
            add_loans(lent_now_, {id});
        }
    }

    // What this body leaves lent to other threads, for whoever calls it
    auto note_lent() -> void {
        for (const auto& [id, how] : state_.lent) {
            auto at{id};
            while (loans_[at].part_of && !loans_[at].region) { at = *loans_[at].part_of; }
            const bool by_param{how.by && params_.contains(*how.by)};
            // One that a local started ends with it
            const bool by_local{how.by && is_local(mod_.tag_of(*how.by)) && !by_param};
            if (by_local) { continue; }
            const auto capture{capture_of(loans_[at])};
            const auto param{params_.find(loans_[at].of.root)};
            if (!capture && (!loans_[at].region || param == params_.end())) { continue; }
            const auto step{loans_[at].of.path.empty()
                                ? THROUGH
                                : std::string_view{loans_[at].of.path.front()}};
            const auto slot{slot_behind(step)};
            note_once(
                own_borrows_.lent,
                body_borrows::lending{
                    .of_capture = capture.has_value(),
                    .index = capture ? *capture : (static_cast<u32>(param->second) << 8U) | slot,
                    .may_write = how.may_write,
                    .by_param  = by_param});
        }
    }

    // Whether a thread may go on using an argument after the call, by something it has to outlive
    [[nodiscard]] static auto may_lend(const comp::signature_regions& sig) -> bool {
        for (const auto& param : sig.params) {
            for (usize own{0}; own < param.slots.size(); ++own) {
                // Where memory came from is no borrow a thread could use
                if (param.slots[own].what == comp::region_slot::kind::ORIGIN) { continue; }
                const auto region{param.regions[own]};
                if (lasts(sig, region)) { return true; }
                for (const auto& into : sig.params) {
                    for (usize s{0}; s < into.slots.size(); ++s) {
                        if (&into != &param &&
                            into.slots[s].what == comp::region_slot::kind::DECLARED &&
                            sig.flows(region, into.regions[s])) {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }

    // A `@[releases]` method that takes a handle waited for it, unless it hands the loan on
    auto take_back(const comp::signature_regions& sig, const argument& handle) -> void {
        if (state_.lent.empty() || sig.params.empty()) { return; }
        const auto& param{sig.params.front()};
        if (!param.ends_contents || param.invalidates) { return; }
        const auto laid{lay_argument(handle.loans, param.regions.size())};
        loan_set   over;
        loan_set   kept;
        for (usize s{0}; s < param.regions.size(); ++s) {
            const auto region{param.regions[s]};
            if (param.slots[s].what != comp::region_slot::kind::DECLARED) { continue; }
            const bool handed_on{std::ranges::any_of(
                sig.result, [&](const auto& from) { return std::ranges::contains(from, region); })};
            add_loans(handed_on || !sig.outlives[region].empty() ? kept : over, laid[s]);
        }
        // One region may hold what another does too
        std::erase_if(over, [&](auto id) { return std::ranges::binary_search(kept, id); });
        // Which of several threads it was isn't known
        const bool one{is_one_thread(over)};
        add_loans(state_.waited, over);
        if (one) { end_lending(over); }
    }

    // What is in both. A handle from outside a loop is waited for only where the loop runs at all
    [[nodiscard]] static auto shared_by(const loan_set& a, const loan_set& b) -> loan_set {
        loan_set out;
        std::ranges::set_intersection(a, b, std::back_inserter(out));
        return out;
    }

    // Whether the loans that threads have of `loans` all went to one of them
    [[nodiscard]] auto is_one_thread(const loan_set& loans) const -> bool {
        stdx::option<inst_id> started;
        for (const auto id : loans) {
            const auto lent{state_.lent.find(id)};
            if (lent == state_.lent.end()) { continue; }
            if (started && *started != lent->second.at) { return false; }
            started = lent->second.at;
            // Those of earlier turns have loans of their own
            const auto& of{loans_[id]};
            if (of.part_of && std::ranges::any_of(state_.lent, [&](const auto& other) {
                    const auto& theirs{loans_[other.first]};
                    return other.first != id && theirs.part_of == of.part_of &&
                           theirs.made == of.made && std::ranges::binary_search(loans, other.first);
                })) {
                return false;
            }
        }
        return true;
    }

    // Whether `name` is of a variant that says something worked, or that it didn't
    [[nodiscard]] static auto variant_says(std::string_view name) noexcept -> stdx::option<bool> {
        if (name == "ok" || name == "some") { return true; }
        if (name == "err" || name == "none") { return false; }
        return stdx::none;
    }
    // Which of the two `r` is written as, a `.none`, a `true` or the callee of an `.ok(x)`
    [[nodiscard]] auto written_as(ref r) const -> stdx::option<bool> {
        if (r == to_ref(well_known::bool_true)) { return true; }
        if (r == to_ref(well_known::bool_false)) { return false; }
        const auto inst{as_inst(r)};
        if (!inst) { return stdx::none; }
        const auto t{mod_.tag_of(*inst)};
        if (t == tag::implicit_access) {
            return variant_says(mod_.string(mod_.data_of(*inst).str));
        }
        if (t != tag::field_val && t != tag::field_ptr) { return stdx::none; }
        // `Option(T).none`
        auto       rec{a_.record(*inst)};
        const auto of{*rec.ref_field()};
        return names_type(of) ? variant_says(rec.str_field()) : stdx::none;
    }

    // What `r` says of the outcomes, as it is now
    [[nodiscard]] auto verdict_of(ref r) const -> verdict {
        const auto inst{as_inst(r)};
        const auto known{inst ? stdx::option<bool>{} : written_as(r)};
        if (known) { return {.never = {*known, !*known}}; }
        if (!inst) { return {}; }
        const auto& all{is_local(mod_.tag_of(*inst)) ? state_.verdicts : verdicts_};
        const auto  found{all.find(*inst)};
        return found == all.end() ? verdict{} : found->second;
    }
    auto set_verdict(inst_id of, verdict says) -> void {
        auto& all{is_local(mod_.tag_of(of)) ? state_.verdicts : verdicts_};
        if (says.says_nothing()) {
            all.erase(of);
        } else {
            all.insert_or_assign(of, std::move(says));
        }
    }
    // What may be written to from elsewhere says nothing from here on
    auto lose_verdicts(const lent_place& p) -> void {
        for (const auto& base : p.bases) {
            lost_verdicts_.insert(base.root);
            state_.verdicts.erase(base.root);
        }
    }

    // Notes what the value `inst` made says of the outcomes, where nothing else has
    auto judge(inst_id inst, tag t) -> void {
        // An operator that calls an impl gave its own, as any call does
        if (a_.operator_calls_.contains(inst)) { return; }
        const auto& d{mod_.data_of(inst)};
        switch (t) {
        case tag::let_value: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            const auto init{rec.ref_field()};
            return set_verdict(inst, init ? verdict_of(*init) : verdict{});
        }
        case tag::load:
        case tag::move:
        case tag::deref:
        case tag::ret_value:    return set_verdict(inst, verdict_of(d.un.operand));
        case tag::await_future: {
            auto says{verdict_of(*a_.record(inst).ref_field())};
            if (const auto known{awaited_.find(inst)}; known != awaited_.end()) {
                add_outcomes(says, known->second);
            }
            return set_verdict(inst, says);
        }
        case tag::bool_not: return set_verdict(inst, verdict_of(d.un.operand).reversed());
        case tag::ref_of:   {
            // What a `let mut` is borrowed as may be given another value before it is read
            const auto of{*a_.record(inst).ref_field()};
            const auto local{as_inst(of)};
            const auto type{type_of(inst_ref(inst))};
            const bool fixed{type && type->is_constant() && local &&
                             mod_.tag_of(*local) != tag::alloc_mut};
            return set_verdict(inst, fixed ? verdict_of(of) : verdict{});
        }
        case tag::failure_is_set: {
            const auto tested{as_inst(d.un.operand)};
            return set_verdict(
                inst, tested ? verdict_of(mod_.data_of(*tested).un.operand).reversed() : verdict{});
        }
        case tag::implicit_access:
        case tag::field_val:       {
            const auto known{written_as(inst_ref(inst))};
            return set_verdict(inst, known ? verdict{.never = {*known, !*known}} : verdict{});
        }
        case tag::cmp_eq:
        case tag::cmp_ne:          return set_verdict(inst, compared(d.bin.lhs, d.bin.rhs, t));
        // Each gave its own where it ran
        case tag::store:
        case tag::call:
        case tag::field_call:
        case tag::bool_and:
        case tag::bool_or:
        case tag::condbr:
        case tag::condbr_comptime:
        case tag::unwrap_branch:
        case tag::eval_branch:
        case tag::block:
        case tag::block_comptime:
        case tag::release:
        case tag::loop:
        case tag::for_iter:
        case tag::match:           return;
        default:                   return set_verdict(inst, {});
        }
    }

    // What `a == b` says, where one side is written as a success, a failure or a `bool`
    [[nodiscard]] auto compared(ref a, ref b, tag t) const -> verdict {
        auto wanted{written_as(b)};
        if (!wanted) {
            wanted = written_as(a);
            std::swap(a, b);
        }
        if (!wanted) { return {}; }
        const auto of{verdict_of(a)};
        return *wanted == (t == tag::cmp_eq) ? of : of.reversed();
    }

    // Goes on where `r` turned out a success or `true`, or else a failure or `false`
    auto assume(ref r, bool held) -> void {
        const auto  says{verdict_of(r)};
        const auto& gone{says.rules_out[held ? 1 : 0]};
        if (!gone.empty()) {
            const auto is_gone{[&](u32 id) { return std::ranges::binary_search(gone, id); }};
            std::erase_if(state_.open, is_gone);
            std::erase_if(state_.ended, [&](const auto& entry) {
                return entry.second.unless && is_gone(*entry.second.unless);
            });
            for (auto& [key, fields] : state_.changed) {
                std::erase_if(fields,
                              [&](const refill& one) { return one.on && is_gone(*one.on); });
                for (auto& one : fields) {
                    if (one.on && is_gone(*one.on ^ 1U)) { one.on.reset(); }
                }
                fields = in_both(fields, fields);
            }
        }
        const auto inst{as_inst(r)};
        if (!inst) { return; }
        const auto& d{mod_.data_of(*inst)};
        switch (mod_.tag_of(*inst)) {
        case tag::let_value:
        case tag::param:
        case tag::alloc_mut: {
            if (lost_verdicts_.contains(*inst)) { return; }
            state_.verdicts[*inst].never[held ? 0 : 1] = true;
            return;
        }
        case tag::load:
        case tag::ret_value: return assume(d.un.operand, held);
        case tag::bool_not:  return assume(d.un.operand, !held);
        case tag::cmp_eq:
        case tag::cmp_ne:    {
            const bool same{held == (mod_.tag_of(*inst) == tag::cmp_eq)};
            if (const auto wanted{written_as(d.bin.rhs)}) {
                assume(d.bin.lhs, *wanted == same);
            } else if (const auto other{written_as(d.bin.lhs)}) {
                assume(d.bin.rhs, *other == same);
            }
            return;
        }
        case tag::failure_is_set:
            if (const auto tested{as_inst(d.un.operand)}) {
                assume(mod_.data_of(*tested).un.operand, !held);
            }
            return;
        default: return;
        }
    }

    // The outcome of the call at `inst`, which may have happened from here on
    auto outcome(inst_id inst, bool held = true) -> u32 {
        auto& known{outcomes_[held ? 1 : 0]};
        if (known) { return *known; }
        const auto id{outcome_of(inst, held)};
        known.emplace(id);
        // What an earlier turn's call did is no longer told by anything
        const auto forget{[&](auto& all) {
            for (auto& [of, says] : all) {
                for (auto& ids : says.rules_out) { std::erase(ids, id); }
            }
            std::erase_if(all, [](const auto& entry) { return entry.second.says_nothing(); });
        }};
        forget(state_.verdicts);
        forget(verdicts_);
        for (auto& [loan, how] : state_.ended) {
            if (how.unless == id) { how.unless.reset(); }
        }
        add_loans(state_.open, {id});
        return id;
    }

    // One that failed is no success, and the other way around
    static auto add_outcomes(verdict& says, const std::array<stdx::option<u32>, 2>& known) -> void {
        if (known[1]) { add_loans(says.rules_out[0], {*known[1]}); }
        if (known[0]) { add_loans(says.rules_out[1], {*known[0]}); }
    }

    // What the result of the call at `inst` says: of the call, and of what it was `given`
    [[nodiscard]] auto verdict_of_call(inst_id                 inst,
                                       ref                     callee,
                                       stdx::option<instance&> called,
                                       gsl::span<const ref>    given) -> verdict {
        if (const auto known{written_as(callee)}) { return {.never = {*known, !*known}}; }
        verdict out;
        add_outcomes(out, outcomes_);
        const auto type{type_of(inst_ref(inst))};
        const bool asks{
            called && type && may_say(*type) && !called->generator &&
            std::ranges::any_of(given, [&](ref r) { return !verdict_of(r).says_nothing(); })};
        if (!asks || !a_.comp_.settle_body(*called)) { return out; }
        const auto known{a_.comp_.borrows_of(*called)};
        for (const auto& one : known ? known->told : std::vector<body_borrows::telling>{}) {
            if (one.param >= given.size()) { continue; }
            const auto of{verdict_of(given[one.param])};
            add_loans(out.rules_out[one.where ? 1 : 0], of.rules_out[one.held ? 1 : 0]);
        }
        return out;
    }

    // Notes what a value that the function gives at `at` says of the parameters and what it freed
    auto note_verdict(inst_id at, const verdict& says) -> void {
        if (!sig_ || !a_.fn_) { return; }
        const auto ruled_out{[&](usize how, u32 id) {
            return says.never[how] || std::ranges::binary_search(says.rules_out[how], id) ||
                   !std::ranges::binary_search(state_.open, id);
        }};
        const auto kept_on_failure{[&](u32 id) {
            const auto gone{state_.ended.find(id)};
            return says.never.front() || gone == state_.ended.end() ||
                   gone->second.why != ending_kind::FREED ||
                   (gone->second.unless && ruled_out(0, *gone->second.unless));
        }};
        for (auto& one : own_borrows_.released) {
            const auto id{released_.find(one.at)};
            const bool known{id != released_.end()};
            one.on_success = one.on_success && known && kept_on_failure(id->second);
            // Every way out that freed it has to have stored something else there
            const bool here{known && state_.ended.contains(id->second)};
            one.replaced =
                one.replaced &&
                (!here || !std::ranges::binary_search(state_.dangling, dangling_key(one)));
        }
        const auto gives{given_type()};
        for (const auto& param : sig_->params) {
            if (!param.on_success || !gives || !regions_.may_fail(*gives)) { continue; }
            for (const auto& [id, how] : state_.ended) {
                const auto& lent{loans_[id]};
                if (!lent.region || lent.of.root != param.inst || kept_on_failure(id)) { continue; }
                report_failed_release(at, param.inst, how.at);
                break;
            }
        }

        const bool first{!std::exchange(gave_, true)};
        note_refills(says);
        if (a_.fn_->generator) { return; }
        std::vector<body_borrows::telling> told;
        for (u32 i{0}; i < sig_->params.size(); ++i) {
            const auto type{type_of(inst_ref(sig_->params[i].inst))};
            if (!type || !may_say(*type)) { continue; }
            for (const bool where : {false, true}) {
                for (const bool held : {false, true}) {
                    // It was that where it can't have been the other
                    const body_borrows::telling one{.param = i, .held = held, .where = where};
                    const bool before{first || std::ranges::contains(own_borrows_.told, one)};
                    if (before &&
                        ruled_out(where ? 1 : 0, outcome_of(sig_->params[i].inst, !held))) {
                        told.emplace_back(one);
                    }
                }
            }
        }
        own_borrows_.told = std::move(told);
    }

    // Memory marked `@[releases(.on_success)]` is the caller's again where the call fails
    auto report_failed_release(inst_id at, inst_id param, inst_id freed) -> void {
        if (!unmarked_.insert(param).second) { return; }
        const auto                   name{a_.record(param).str_field()};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(freed), fmt::format("`{}` is freed here", name)));
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(at),
            sema::error::BORROW_OUTLIVED,
            fmt::format(
                "This may be a failure after `{0}` was freed, but `@[releases(.on_success)]` "
                "says that the caller keeps `{0}` then; free it only where nothing fails "
                "any more, or mark it `@[releases]`",
                name),
            std::move(notes));
    }

    // Whether the pattern `at` matches only a success or a failure, and whether it is all of them
    struct pattern_says {
        bool held;
        bool whole;
    };
    [[nodiscard]] auto said_by(inst_id at) const -> stdx::option<pattern_says> {
        const auto variant{[&](gsl::span<const inst_id> body) {
            return body.empty() ? stdx::none : written_as(mod_.data_of(body.back()).un.operand);
        }};
        switch (mod_.tag_of(at)) {
        case tag::pat_bound: {
            const auto inner{as_inst(mod_.data_of(at).bin.lhs)};
            return inner ? said_by(*inner) : stdx::none;
        }
        case tag::pat_deref: {
            const auto inner{as_inst(mod_.data_of(at).un.operand)};
            return inner ? said_by(*inner) : stdx::none;
        }
        case tag::pat_value: {
            const auto held{variant(a_.record(at).body_field())};
            return held ? stdx::option<pattern_says>{{*held, true}} : stdx::none;
        }
        case tag::pat_call: {
            auto       rec{a_.record(at)};
            const auto held{variant(rec.body_field())};
            if (!held) { return stdx::none; }
            const bool whole{std::ranges::all_of(rec.refs_field(), [&](ref r) {
                const auto inner{as_inst(r)};
                return inner && (mod_.tag_of(*inner) == tag::pat_wildcard ||
                                 mod_.tag_of(*inner) == tag::pat_capture);
            })};
            return pattern_says{*held, whole};
        }
        default: return stdx::none;
        }
    }
    // Which of the two the value an arm with `patterns` runs for is, past those already `covered`
    [[nodiscard]] auto said_by_arm(gsl::span<const ref> patterns,
                                   bool                 guarded,
                                   std::array<bool, 2>& covered) const -> stdx::option<bool> {
        std::array<bool, 2> may{};
        std::array<bool, 2> whole{};
        for (const auto r : patterns) {
            const auto inst{as_inst(r)};
            const auto says{inst ? said_by(*inst) : stdx::none};
            for (const bool held : {false, true}) {
                if (says && says->held != held) { continue; }
                may[held ? 1 : 0]   = !covered[held ? 1 : 0];
                whole[held ? 1 : 0] = whole[held ? 1 : 0] || (says && says->whole);
            }
        }
        for (usize i{0}; i < covered.size() && !guarded; ++i) {
            covered[i] = covered[i] || whole[i];
        }
        return may[0] == may[1] ? stdx::none : stdx::option<bool>{may[1]};
    }

    // Whether a pattern matches only a failure, `.err(_)` or `.none`
    [[nodiscard]] auto names_failure(gsl::span<const inst_id> pattern) const -> bool {
        return std::ranges::any_of(pattern, [&](inst_id at) {
            if (mod_.tag_of(at) == tag::implicit_access) {
                const auto name{mod_.string(mod_.data_of(at).str)};
                return name == "err" || name == "none";
            }
            bool found{false};
            each_operand(
                at,
                [](ref) {},
                [&](gsl::span<const inst_id> nested) { found = found || names_failure(nested); });
            return found;
        });
    }

    // A value that turned out to be a failure holds no thread
    auto drop_failed(ref tested) -> void {
        if (state_.lent.empty()) { return; }
        auto held{all_of(loans_of(tested))};
        // But for one that the failure itself carries
        const auto p{place_of(tested)};
        const auto failure{p ? field_of(*p, "err") : stdx::none};
        const auto kept{failure ? all_of(loans_at(*failure)) : loan_set{}};
        std::erase_if(held, [&](u32 id) { return std::ranges::binary_search(kept, id); });
        if (is_one_thread(held)) { end_lending(held); }
    }

    auto note_kept(u32 id, const keeping& how) -> void {
        auto& all{state_.kept[id]};
        if (!std::ranges::contains(all, how)) { all.emplace_back(how); }
    }

    // What a call keeps for as long as another of its borrows lasts has to last as long
    auto keep_longer(inst_id at, const comp::signature_regions& sig, gsl::span<const argument> args)
        -> void {
        if (sig.kept.empty()) { return; }
        const auto lent_in{[&](u32 region) {
            loan_set out;
            for (usize i{0}; i < args.size(); ++i) {
                const auto& regions{sig.params[i].regions};
                const auto  laid{lay_argument(args[i].loans, regions.size())};
                for (usize s{0}; s < regions.size(); ++s) {
                    if (regions[s] == region) { add_loans(out, laid[s]); }
                }
            }
            return out;
        }};
        for (const auto& [longer, shorter] : sig.kept) {
            const auto by{lent_in(shorter)};
            auto       held{lent_in(longer)};
            // Memory goes with whatever its allocator borrows
            for (const auto id : loan_set{held}) { add_loans(held, loans_[id].sources); }
            for (const auto id : held) {
                for (const auto keeper : by) {
                    const auto& of{loans_[keeper]};
                    // What a borrow reaches says no more than the borrow does
                    const bool data{of.region && sig_->regions[*of.region].what ==
                                                     comp::region_term::kind::HELD};
                    const bool inner{!of.of.path.empty() && is_behind_slot(of.of.path.front()) &&
                                     std::ranges::any_of(by, [&](u32 other) {
                                         const auto& at{loans_[other].of};
                                         return at.root == of.of.root && !at.path.empty() &&
                                                at.path.front() == THROUGH;
                                     })};
                    const bool part{inner ||
                                    (of.part_of && std::ranges::binary_search(by, *of.part_of))};
                    // Where a value's memory came from says nothing of how long the value is there
                    if (id == keeper || of.contents || of.origin || part || data) { continue; }
                    const keeping how{keeper, at};
                    if (!lasts_as_long(loans_[id], of)) {
                        report_kept(id, how);
                    } else if (!loans_[id].region) {
                        note_kept(id, how);
                    }
                }
            }
        }
    }

    auto end_lending(const loan_set& loans) -> void {
        for (const auto id : loans) {
            state_.running.erase(id);
            state_.lent.erase(id);
            // So are the parts of earlier turns, which a list of handles gives back as one
            std::erase_if(state_.lent, [&](const auto& entry) {
                const auto& lent{loans_[entry.first]};
                return lent.part_of && lent.part_of == loans_[id].part_of &&
                       lent.made == loans_[id].made;
            });
        }
    }

    // What `type` leads to through every reference around it, and how many those are
    [[nodiscard]] static auto behind_references(const types::type& type)
        -> std::pair<gsl::not_null<const types::type*>, usize> {
        gsl::not_null<const types::type*> own{&type};
        usize                             count{0};
        while (const auto reached{types::pointee_of(*own)}) {
            own = reached.raw();
            ++count;
        }
        return {own, count};
    }

    // A call of a closure uses what it captured by reference
    auto touch_captured(inst_id at, const types::type& type, const slot_loans& loans) -> void {
        if (state_.lent.empty()) { return; }
        const auto [own, behind]{behind_references(type)};
        const auto closure{own->get_data().as_opt<types::closure_t>()};
        if (!closure) { return; }
        usize first{behind};
        for (const auto& capture : closure->captures) {
            const bool writes{capture.mode == types::capture_mode::MUT_REF};
            if ((writes || capture.mode == types::capture_mode::REF) && first < loans.size()) {
                for (const auto id : loans[first]) {
                    if (loans_[id].contents) { continue; }
                    const std::vector bases{loans_[id].of};
                    touch(at, bases, writes);
                }
            }
            first += slot_count(*capture.storage_type);
        }
    }

    // What the call at `inst` calls, by its own name
    [[nodiscard]] auto target_of(inst_id inst) const -> const instance* {
        const auto target{a_.callees_.find(inst)};
        return target == a_.callees_.end() ? nullptr : target->second.get();
    }

    // What a function written in a body does with its parameters' borrows
    [[nodiscard]] auto borrows_known(instance& fn) -> stdx::option<const body_borrows&> {
        if (!fn.is_literal || fn.generator || !a_.comp_.settle_body(fn)) { return stdx::none; }
        return a_.comp_.borrows_of(fn);
    }

    // The function `r` names or, for a closure, runs
    [[nodiscard]] auto function_at(ref r) const -> stdx::option<instance&> {
        const auto inst{as_inst(r)};
        if (!inst) { return stdx::none; }
        if (const auto type{type_of(r)}) {
            const auto reached{types::pointee_of(*type)};
            if (const auto body{a_.comp_.closure_body(reached ? *reached : *type)}) {
                return *body;
            }
        }
        const auto value{a_.values_.find(*inst)};
        const auto item{value == a_.values_.end() ? stdx::none
                                                  : value->second.template as_opt<function_ref>()};
        return item ? stdx::option<instance&>{*item->fn} : stdx::none;
    }

    // The types of the parameters of the function `r` is
    [[nodiscard]] auto params_of(ref r) const -> std::vector<gsl::not_null<const types::type*>> {
        std::vector<gsl::not_null<const types::type*>> out;
        if (const auto fn{function_at(r)}) {
            out.assign(fn->params.begin(), fn->params.end());
            return out;
        }
        const auto type{type_of(r)};
        const auto of{type ? types::pointee_of(*type) : stdx::none};
        const auto fn{type ? (of ? *of : *type).get_data().as_opt<types::function>() : stdx::none};
        if (!fn) { return out; }
        for (const auto& param : fn->params) { out.emplace_back(param.get()); }
        return out;
    }

    // Leaves a function given for an `impl Fn<'s>(x: &'s T)` to be checked once its body is known
    auto note_given_functions(inst_id                        inst,
                              const instance&                fn,
                              const comp::signature_regions& sig,
                              gsl::span<const ref>           written,
                              usize                          skipped) -> void {
        for (usize i{0}; i < written.size() && i + skipped < sig.params.size(); ++i) {
            const auto given{function_at(written[i])};
            const auto param{sig.params[i + skipped].inst};
            const auto type{type_of(written[i])};
            const auto takes{params_of(written[i])};
            auto       lent{regions_.lent_per_call(fn, param, takes, false)};
            if (lent.empty()) { continue; }
            auto outside{regions_.lent_per_call(fn, param, takes, true)};
            if (!given) {
                if (type) { check_unknown_function(inst, i + skipped, *type, outside); }
                continue;
            }
            regions_.check_later({
                .owner   = &a_.u_,
                .at      = a_.arg_src(a_.src_of(inst), i + skipped).value_or(a_.src_of(inst)),
                .given   = given.get(),
                .lent    = std::move(lent),
                .outside = std::move(outside),
            });
        }
    }

    // One known only by its type may give back whatever it is lent
    auto check_unknown_function(inst_id                           inst,
                                usize                             index,
                                const types::type&                type,
                                const std::vector<lent_argument>& outside) -> void {
        const auto of{types::pointee_of(type)};
        const auto fn{(of ? *of : type).get_data().as_opt<types::function>()};
        if (outside.empty() || !fn) { return; }
        const bool gives{std::ranges::any_of(
            regions_.slots_of(fn->return_type), [](const comp::region_slot& slot) {
                return slot.what != comp::region_slot::kind::ORIGIN;
            })};
        if (!gives) { return; }
        a_.comp_.report_borrow(
            a_.u_,
            a_.arg_src(a_.src_of(inst), index).value_or(a_.src_of(inst)),
            sema::error::BORROW_OUTLIVED,
            "This function may give back what it is lent for one call, and its type doesn't say "
            "otherwise; give the function itself, or a closure that calls it");
    }

    // What a call of a closure keeps of its arguments goes to what the closure captured
    auto keep_in_captures(inst_id                        inst,
                          ref                            callee,
                          const comp::signature_regions& sig,
                          const body_borrows&            known,
                          const std::vector<argument>&   args) -> void {
        if (known.kept.empty()) { return; }
        const auto run{closure_called(inst, callee)};
        if (!run.type) { return; }
        const auto captures{captured_loans(*run.type, run.loans)};
        for (const auto& [slot, region] : known.kept) {
            loan_set given;
            for (usize i{0}; i < args.size() && i < sig.params.size(); ++i) {
                const auto& param{sig.params[i]};
                const auto  laid{lay_argument(args[i].loans, param.regions.size())};
                for (usize s{0}; s < param.regions.size(); ++s) {
                    if (param.regions[s] == region) { add_loans(given, laid[s]); }
                }
            }
            if (const auto into{captures.find(slot)}; into != captures.end()) {
                keep_in(inst, into->second, given);
            }
        }
    }

    // The loans of each place a closure of `type` captured by reference, by capture slot
    [[nodiscard]] auto captured_loans(const types::type& type, const slot_loans& loans)
        -> ankerl::unordered_dense::map<u32, loan_set> {
        ankerl::unordered_dense::map<u32, loan_set> out;
        for (auto& [slot, lent] : captured_slots(type, loans, true)) {
            if (!lent.empty()) { out.emplace(slot, std::move(lent.front())); }
        }
        return out;
    }

    // The loans of all that a closure of `type` captured, or only of what it may write to
    [[nodiscard]] auto
    captured_slots(const types::type& type, const slot_loans& loans, bool writable = false)
        -> ankerl::unordered_dense::map<u32, slot_loans> {
        ankerl::unordered_dense::map<u32, slot_loans> out;
        const auto [own, behind]{behind_references(type)};
        const auto closure{closure_in(*own)};
        const auto fn{closure ? a_.comp_.closure_body(*own) : stdx::none};
        if (!fn || !fn->env) { return out; }
        const auto known{a_.comp_.borrows_of(*fn)};
        usize      first{behind};
        for (u32 i{0}; i < closure->captures.size(); ++i) {
            const auto& capture{closure->captures[i]};
            const auto  slot{std::ranges::find(fn->env->fields, stdx::option<u32>{i})};
            const auto  count{slot_count(*capture.storage_type)};
            if (!writable || capture.mode == types::capture_mode::MUT_REF) {
                const auto place{static_cast<u32>(slot - fn->env->fields.begin())};
                auto&      held{out[place]};
                for (usize s{first}; s < std::min(first + count, loans.size()); ++s) {
                    held.emplace_back(loans[s]);
                }
                // One of its own keeps what an earlier call moved from field to field
                const bool own_copy{capture.mode == types::capture_mode::VALUE ||
                                    capture.mode == types::capture_mode::OWNED};
                if (own_copy && known &&
                    std::ranges::contains(known->shuffled,
                                          body_borrows::shuffling::CAPTURED | place,
                                          &body_borrows::shuffling::param)) {
                    held.assign(held.size(), all_of(held));
                }
            }
            first += count;
        }
        return out;
    }

    // Ends what was borrowed from inside each argument the signature says a call may move
    auto end_marked(inst_id                        inst,
                    const comp::signature_regions& sig,
                    const std::vector<argument>&   args,
                    stdx::option<instance&>        called) -> void {
        const bool makes_future{called && called->generator};
        // What an impl for many types ends is known by its body, or not until that is read
        const bool asks{called && is_impl_for_many(*called)};
        const auto by_body{asks && a_.comp_.settle_body(*called)
                               ? a_.comp_.borrows_of(*called).materialize()
                               : stdx::none};
        for (usize i{0}; i < args.size(); ++i) {
            // One that calls itself isn't read yet, so it may do anything to its receiver
            const auto& given{sig.params[i].type};
            const bool  unread{asks && !by_body && i == 0 && called->self_modifier && given &&
                               given->get_kind() == types::type_kind::REFERENCE &&
                               !given->is_constant()};
            const bool unmarked{unread || (by_body && std::ranges::contains(by_body->unmarked, i))};
            if (!sig.params[i].ends_contents && !unmarked) { continue; }
            const auto& type{sig.params[i].type};
            // A handle taken by value was waited for, which `take_back` sees to
            const bool handle{type && !types::pointee_of(*type) &&
                              type->get_kind() != types::type_kind::SLICE};
            if (handle && !sig.params[i].invalidates) { continue; }
            // What a pack was given to write may each change
            if (!type) {
                for (const auto id : all_of(args[i].loans)) {
                    if (!loans_[id].writable) { continue; }
                    if (makes_future) {
                        later_.insert(id);
                    } else {
                        invalidate_lent(inst, id);
                    }
                }
                continue;
            }
            if (type->get_kind() == types::type_kind::SLICE && !sig.params[i].invalidates) {
                const auto unless{sig.params[i].on_success ? stdx::option<u32>{outcome(inst)}
                                                           : stdx::none};
                if (makes_future) {
                    for (const auto id : all_of(args[i].loans)) {
                        freed_later_.insert_or_assign(id, unless);
                    }
                } else {
                    end_freed(inst, args[i], false, unless);
                }
                continue;
            }
            if (!args[i].at) { continue; }
            auto p{*args[i].at};
            if (type->get_kind() == types::type_kind::SLICE) {
                auto element{element_of(p)};
                if (!element) { continue; }
                p = std::move(*element);
            }
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            // The body of a future or a generator runs later
            if (makes_future) {
                if (args[i].loans.empty()) { continue; }
                for (const auto id : args[i].loans.front()) { later_.insert(id); }
                continue;
            }
            invalidate(inst, p, ending_kind::INVALIDATED, sig.params[i].invalidates || unmarked);
            // The call was given what it ends itself
            for (usize k{0}; k < args.size(); ++k) {
                if (k != i) { use(inst, args[k].loans); }
            }
        }
    }

    // A function known only by its type may change what each `&mut` it is given lends
    auto may_change(inst_id                          inst,
                    stdx::option<const types::type&> callee,
                    const std::vector<argument>&     args) -> void {
        const auto of{callee ? types::pointee_of(*callee) : stdx::none};
        const auto known{callee ? (of ? *of : *callee).get_data().as_opt<types::function>()
                                : stdx::none};
        for (usize i{0}; i < args.size(); ++i) {
            const auto& arg{args[i]};
            const bool  reads{known && i < known->params.size() && known->params[i]->is_constant()};
            if (!arg.at || arg.at->type->is_constant() || reads) { continue; }
            auto p{*arg.at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) {
                deref(p);
            } else if (p.type->get_kind() == types::type_kind::SLICE) {
                auto element{element_of(p)};
                if (!element) { continue; }
                p = std::move(*element);
            } else {
                continue;
            }
            invalidate(inst, p, ending_kind::INVALIDATED);
        }
    }

    // What a call is lent by one parameter, and the loans known to be in fields of it
    struct lent_fields {
        usize      param;
        lent_place at;
        // One of them, by the local that holds it and the field of what is lent
        struct held_loan {
            inst_id     root;
            placed_loan one;
            place_path  field;
            bool        exact;
        };
        std::vector<held_loan> held{};

        [[nodiscard]] auto holds(u32 id) const -> bool {
            return std::ranges::any_of(held, [&](const auto& by) { return by.one.id == id; });
        }
    };

    // Has each field of `at` that a call gave what another held hold it too, in the field's slots
    auto move_between_slots(const lent_fields&  given,
                            const lent_place&   at,
                            const place_path&   field,
                            const body_borrows& known) -> void {
        for (bool grew{true}; grew;) {
            grew = false;
            for (const auto& [param, from, to] : known.shuffled) {
                if (param != given.param || !covers(field, to)) { continue; }
                const auto into{place_at(at, past(to, field.size()))};
                const auto source{covers(field, from) ? place_at(at, past(from, field.size()))
                                                      : stdx::option<lent_place>{at}};
                if (!into || !source) { continue; }
                // A body that moves none from slot to slot leaves each in its own
                const bool crosses{(param & body_borrows::shuffling::CAPTURED) != 0 ||
                                   std::ranges::contains(known.mixed, param)};
                for (const auto& base : source->bases) {
                    const auto held{held_by(base.root)};
                    const auto target{std::ranges::find(into->bases, base.root, &place_base::root)};
                    if (!held || target == into->bases.end()) { continue; }
                    const slot_loans before{*held};
                    const bool       paired{base.slots.size() == target->slots.size()};
                    for (usize i{0}; i < base.slots.size(); ++i) {
                        const auto slot{base.slots[i]};
                        if (!slot || *slot >= before.size()) { continue; }
                        const auto moved{held_in(base, *slot, before[*slot])};
                        for (usize k{0}; k < target->slots.size(); ++k) {
                            const auto other{target->slots[k]};
                            if (!other || (paired && k != i) || *other >= before.size() ||
                                (!crosses && *other != *slot)) {
                                continue;
                            }
                            const auto had{held_in(*target, *other, before[*other])};
                            if (std::ranges::includes(had, moved)) { continue; }
                            add_held(*target, *other, moved);
                            const auto now{held_by(base.root)};
                            grew = grew || (now && *other < now->size() &&
                                            held_in(*target, *other, (*now)[*other]) != had);
                        }
                    }
                }
            }
        }
    }

    // Adds what is known to be in fields of the value at `at`, which is `field` of what is lent
    auto gather_held(lent_fields&        given,
                     const lent_place&   at,
                     const place_path&   field,
                     const body_borrows& known) -> void {
        move_between_slots(given, at, field, known);
        for (const auto& base : at.bases) {
            const auto all{state_.placed.find(base.root)};
            const bool again{!field.empty() &&
                             std::ranges::contains(given.at.bases, base.root, &place_base::root)};
            if (all == state_.placed.end() || base.within || again || is_renamed(at, base)) {
                continue;
            }
            std::vector<placed_loan> here;
            for (const auto& one : state_.placed[base.root]) {
                if (covers(base.path, one.field)) { here.emplace_back(one); }
            }
            // One moved into a field may be moved on from there
            for (usize k{0}; k < here.size(); ++k) {
                for (const auto& [param, from, to] : known.shuffled) {
                    if (param != given.param || !covers(field, to)) { continue; }
                    const auto within{joined(base.path, past(from, field.size()))};
                    auto       one{here[k]};
                    if (covers(field, from) && !overlaps(within, one.field)) { continue; }
                    one.field = joined(base.path, past(to, field.size()));
                    place_loan(state_, base.root, one);
                    note_once(here, one);
                }
            }
            // Any other borrow leads out of the struct, and isn't ended by what the call changes
            std::erase_if(here, [&](const placed_loan& one) { return !loans_[one.id].contents; });
            for (auto& one : here) {
                auto of{joined(field, past(one.field, base.path.size()))};
                given.held.emplace_back<lent_fields::held_loan>({.root  = base.root,
                                                                 .one   = std::move(one),
                                                                 .field = std::move(of),
                                                                 .exact = is_exact(at, base)});
            }
        }
    }

    // Where `field` of what is at `p` is, through each borrow on the way there
    [[nodiscard]] auto place_at(lent_place p, const place_path& field) -> stdx::option<lent_place> {
        for (const auto step : field) {
            if (step == THROUGH) {
                if (p.type->get_kind() != types::type_kind::REFERENCE) { return stdx::none; }
                deref(p);
                continue;
            }
            if (const auto array{p.type->get_data().as_opt<types::array>()};
                array && is_element(step)) {
                for (auto& base : p.bases) { base.path.emplace_back(step); }
                p.type = &array->underlying;
                continue;
            }
            auto next{field_of(std::move(p), step)};
            if (!next) { return stdx::none; }
            p = std::move(*next);
        }
        return p;
    }

    [[nodiscard]] auto fields_given(const comp::signature_regions& sig,
                                    const std::vector<argument>&   args,
                                    const body_borrows& known) -> std::vector<lent_fields> {
        std::vector<lent_fields> out;
        if (known.refilled.empty() && known.shuffled.empty()) { return out; }
        for (usize i{0}; i < args.size(); ++i) {
            const auto& type{sig.params[i].type};
            if (!args[i].at || !type || type->get_kind() != types::type_kind::REFERENCE) {
                continue;
            }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            lent_fields given{.param = i, .at = std::move(p)};
            gather_held(given, given.at, {}, known);
            // What a borrow in it leads to may be held under another name as well
            std::vector<place_path> beyond;
            for (const auto& one : known.refilled) {
                for (const auto& field : one.fields) {
                    const auto last{std::ranges::find(field | std::views::reverse, THROUGH)};
                    if (one.param == i && last != field.rend()) {
                        note_once(beyond, place_path{field.begin(), last.base()});
                    }
                }
            }
            for (const auto& field : beyond) {
                if (const auto at{place_at(given.at, field)}) {
                    gather_held(given, *at, field, known);
                }
            }
            out.emplace_back(std::move(given));
        }
        return out;
    }

    // Whether the body behind `known` refilled `field` of `param` on each way out of one kind
    [[nodiscard]] static auto refills(const body_borrows& known,
                                      usize               param,
                                      const place_path&   field,
                                      bool                on_success,
                                      bool                always) -> bool {
        bool any{false};
        for (const auto& one : known.refilled) {
            if (one.param != param || one.on_success != on_success || always == bool{one.slot}) {
                continue;
            }
            any = true;
            if (std::ranges::none_of(one.fields,
                                     [&](const auto& by) { return covers(by, field); })) {
                return false;
            }
        }
        // One that is never left that way without the change says nothing against it
        return any || !always;
    }

    // Tells what a call left in the fields of what it was `given`, now that it has run
    auto settle_fields(inst_id                                          inst,
                       const lent_fields&                               given,
                       const body_borrows&                              known,
                       std::vector<argument>&                           args,
                       const change_map&                                changes,
                       const ankerl::unordered_dense::map<u32, ending>& before) -> void {
        const auto type{type_of(inst_ref(inst))};
        const bool fails{type && may_say(*type)};
        const auto changes_by{[&](bool other) {
            return std::ranges::any_of(known.changed, [&](const auto& one) {
                return (one.param != given.param) == other;
            });
        }};
        const bool changed{changes_by(false)};
        // Where another argument may have made the change, only what is always refilled was
        const bool own{changed && !changes_by(true)};
        for (const auto& [root, one, field, exact] : given.held) {
            const auto gone{state_.ended.find(one.id)};
            const bool ended{gone != state_.ended.end() && !before.contains(one.id)};
            if (ended && std::ranges::any_of(known.reads, [&](const auto& read) {
                    return read.slot && read.param == given.param && covers(field, read.field);
                })) {
                report(one.id, inst, gone->second);
            }
            if (!exact) { continue; }
            const bool succeeding{refills(known, given.param, field, true, !ended || !own)};
            const bool failing{refills(known, given.param, field, false, !ended || !own)};
            if (succeeding && failing) {
                empty_field(root, one.field);
            } else if (ended && succeeding && fails) {
                exchange_held(inst, root, one);
            } else {
                continue;
            }
            // Nor does the call give it back
            const auto still{state_.held.find(given.at.bases.front().root)};
            const bool kept{still != state_.held.end() && holds(still->second, one.id)};
            for (auto& slot : args[given.param].loans) {
                if (!kept) { std::erase(slot, one.id); }
            }
        }

        for (const auto& base : given.at.bases) {
            // A capture that is a borrow is one from its own name on
            auto named{base};
            if (named.path.empty()) { named.path.emplace_back(THROUGH); }
            const auto own_field{owner_of(named)};
            for (const auto& [of, from, to] : known.shuffled) {
                if (of != given.param || !own_field) { continue; }
                note_once(own_borrows_.shuffled,
                          body_borrows::shuffling{.param = own_field->first,
                                                  .from  = joined(own_field->second, from),
                                                  .to    = joined(own_field->second, to)});
            }
            const auto param{lent_by(base)};
            if (!param) { continue; }
            const auto prefix{past(base.path, 1)};
            for (const auto& read : known.reads) {
                if (read.param != given.param || read.slot) { continue; }
                auto field{prefix};
                field.insert(field.end(), read.field.begin(), read.field.end());
                note_read_before(*param, field, changes);
            }
            if (!is_exact(given.at, base)) { continue; }
            for (auto& [key, fields] : state_.changed) {
                if (key.first != *param) { continue; }
                const auto          had{changes.find(key)};
                std::vector<refill> all;
                for (const auto& one : known.refilled) {
                    if (one.param != given.param) { continue; }
                    for (const auto& field : one.fields) {
                        const bool always{!one.slot};
                        const bool both{refills(known, given.param, field, true, always) &&
                                        refills(known, given.param, field, false, always)};
                        if (!both && (!one.on_success || !fails)) { continue; }
                        auto whole{prefix};
                        whole.insert(whole.end(), field.begin(), field.end());
                        // Where it changed nothing, a field is as it was
                        const bool was{had == changes.end() || is_refilled(had->second, whole)};
                        if (!always && (!changed || !was)) { continue; }
                        all.emplace_back(refill{.field = std::move(whole),
                                                .on    = both ? stdx::option<u32>{}
                                                              : stdx::option<u32>{outcome(inst)}});
                        if (!both) { DISCARD(outcome(inst, false)); }
                    }
                }
                if (!changed && had != changes.end()) { fields = had->second; }
                for (const auto& one : all) { add_refill(fields, one); }
            }
        }
    }

    // The same as `note_read`, for a call that ran where the fields were as `changes` says
    auto note_read_before(u32 param, const place_path& field, const change_map& changes) -> void {
        auto now{std::exchange(state_.changed, changes)};
        note_read(param, stdx::none, field);
        state_.changed = std::move(now);
    }

    // Has the field that `one` is in hold it only where the call at `inst` failed to refill it
    auto exchange_held(inst_id inst, inst_id root, const placed_loan& one) -> void {
        const auto held{state_.held.find(root)};
        if (held == state_.held.end() || one.slot >= held->second.size()) { return; }
        auto now{one.id};
        if (!left_in_.contains(one.id)) {
            const auto [known, fresh]{left_.try_emplace(one.id, static_cast<u32>(loans_.size()))};
            now = known->second;
            if (fresh) {
                auto copy{loans_[one.id]};
                loans_.emplace_back(std::move(copy));
                left_in_.insert(now);
                twin_of_.try_emplace(now, stands_for(one.id));
            }
            empty_field(root, one.field);
            add_loans(held->second[one.slot], {now});
            place_loan(state_, root, {.slot = one.slot, .id = now, .field = one.field});
        }
        state_.ended.insert_or_assign(now,
                                      ending{ending_kind::INVALIDATED, inst, outcome(inst, false)});
    }

    // Refuses one thing for two arguments, where the body reads by one past a change by the other
    auto check_crossings(inst_id                      inst,
                         const instance&              called,
                         const std::vector<argument>& args,
                         const body_borrows&          known) -> void {
        const auto places{[&](const body_borrows::lent_part& by) {
            std::vector<place_base> out;
            if (by.param >= args.size() || by.slot >= args[by.param].loans.size()) { return out; }
            for (const auto id : args[by.param].loans[by.slot]) {
                const auto& lent{loans_[id]};
                if (lent.type && !may_own(*lent.type)) { continue; }
                for (auto at : lent.contents ? lent.places : std::vector{lent.of}) {
                    at.path = joined(at.path, by.field);
                    if (!at.within) { out.emplace_back(std::move(at)); }
                }
            }
            return out;
        }};
        for (const auto& [read, changed] : known.crossings) {
            const auto theirs{places(changed)};
            for (const auto& x : places(read)) {
                for (const auto& y : theirs) {
                    if (x.root == y.root && overlaps(x.path, y.path)) {
                        return report_crossing(inst, called, x.root);
                    }
                    // Whoever called this may have been given one thing twice as well
                    const auto from{part_of_lent(x)};
                    const auto by{part_of_lent(y)};
                    if (from && by && (from->param != by->param || from->slot != by->slot)) {
                        note_once(own_borrows_.crossings,
                                  body_borrows::crossing{.read = *from, .changed = *by});
                    }
                }
            }
        }
    }
    // What a call of `fn` goes by, which its body may say more of
    [[nodiscard]] auto signature_for(instance& fn) -> stdx::option<const comp::signature_regions&> {
        // Where nothing else crosses them, a call of itself doesn't either
        if (apart_ && a_.fn_ && &fn == a_.fn_.raw()) { return apart_; }
        const bool open{!a_.comp_.borrows_of(fn) && !a_.comp_.in_body_of(fn)};
        if (open && regions_.apart_signature(fn)) { DISCARD(a_.comp_.settle_body(fn)); }
        return regions_.known_signature(fn);
    }

    // Keeps what a call is given for once the body of `called` is known
    auto defer_crossings(inst_id inst, const instance& called, const std::vector<argument>& args)
        -> void {
        // What is only asked about calls nothing
        if (a_.comp_.probing() || apart_) { return; }
        crossing_call one{.caller = a_.fn_,
                          .called = &called,
                          .u      = &a_.u_,
                          .src    = mod_.src_of(inst),
                          .given  = {}};
        for (u32 i{0}; i < args.size(); ++i) {
            for (u32 s{0}; s < args[i].loans.size(); ++s) {
                for (const auto id : args[i].loans[s]) {
                    const auto& lent{loans_[id]};
                    if (lent.type && !may_own(*lent.type)) { continue; }
                    for (const auto& at : lent.contents ? lent.places : std::vector{lent.of}) {
                        if (at.within) { continue; }
                        auto       part{part_of_lent(at)};
                        const bool whole{part && part->field.size() + 1 == at.path.size()};
                        one.given.emplace_back<crossing_call::place>(
                            {.param = i,
                             .slot  = s,
                             .root  = at.root,
                             .path  = {at.path.begin(), at.path.end()},
                             .name  = is_named(at.root) ? fmt::format("`{}`", name_at(at.root))
                                                        : std::string{"one value"},
                             .part  = std::move(part),
                             .whole = whole});
                    }
                }
            }
        }
        a_.comp_.crossing_calls().emplace_back(std::move(one));
    }
    // The parameter's borrow that `id` is
    [[nodiscard]] auto first_from(u32 id) const -> stdx::option<change_key> {
        const auto& of{loans_[id].of};
        const auto  param{params_.find(of.root)};
        if (!loans_[id].region || param == params_.end() || of.path.empty()) { return stdx::none; }
        return change_key{static_cast<u32>(param->second), slot_behind(of.path.front())};
    }
    auto report_crossing(inst_id at, const instance& called, inst_id root) -> void {
        const auto shown{is_named(root) ? fmt::format("`{}`", name_at(root))
                                        : std::string{"one value"}};
        analysis::report_crossing(a_.comp_, a_.u_, mod_.src_of(at), called, shown);
    }

    // Ends what a call changes through borrows that its arguments only hold, which its body tells
    auto change_held(inst_id                                      inst,
                     ref                                          callee,
                     stdx::option<instance&>                      called,
                     stdx::option<const comp::signature_regions&> sig,
                     std::vector<argument>&                       args,
                     gsl::span<const ref>                         written,
                     usize                                        skipped) -> void {
        std::vector<loan_set> held(args.size());
        bool                  any{false};
        const bool            aligned{sig && args.size() == sig->params.size()};
        for (usize i{0}; i < args.size(); ++i) {
            const auto type{aligned                        ? sig->params[i].type
                            : i < skipped                  ? type_of(callee)
                            : i - skipped < written.size() ? type_of(written[i - skipped])
                                                           : stdx::none};
            const auto all{all_of(args[i].loans)};
            any = any || std::ranges::any_of(all, [&](u32 id) { return !loans_[id].contents; });
            if (type) {
                held[i] = held_to_write(*type, args[i]);
                continue;
            }
            // The values of a pack are each given by themselves
            for (const auto id : all) {
                if (loans_[id].writable && !loans_[id].contents) { add_loans(held[i], {id}); }
            }
        }
        if (!any) { return; }

        const bool later{called && called->generator};
        const auto change{[&](u32 id, const loan_set& own) {
            // What a `dyn` holds includes where its memory came from
            if (loans_[id].source_only) { return; }
            if (later) {
                note_through(id, inst);
                later_.insert(id);
            } else {
                change_lent(inst, id, own);
            }
        }};
        const bool settled{called && a_.comp_.settle_body(*called)};
        const auto found{settled ? a_.comp_.borrows_of(*called) : stdx::none};
        if (!found || !aligned) {
            if (called && a_.comp_.in_body_of(*called)) { defer_crossings(inst, *called, args); }
            const bool spread{found && !found->changed.empty()};
            if (called && !spread && !is_assumed(*called)) { return; }
            for (usize i{0}; i < args.size(); ++i) {
                const auto own{all_of(args[i].loans)};
                for (const auto id : held[i]) { change(id, own); }
            }
            return;
        }

        // Settling another body may move what this one found
        const body_borrows known{*found};
        check_crossings(inst, *called, args, known);
        // One that calls a body still being read may yet turn out to do more
        const bool unsettled{
            std::ranges::contains(a_.comp_.crossing_calls(), called.raw(), [](const auto& one) {
                return one.caller.raw();
            })};
        if (unsettled) { defer_crossings(inst, *called, args); }
        apply_changes(inst, *called, *sig, args, known, later);
    }

    // Those of `ids` that `given` may hold in `field` of what it lends
    [[nodiscard]] auto held_at(const argument& given, const place_path& field, loan_set ids) const
        -> loan_set {
        if (!given.at || given.at->type->get_kind() == types::type_kind::REFERENCE) { return ids; }
        std::erase_if(ids, [&](u32 id) {
            return std::ranges::all_of(given.at->bases, [&](const place_base& base) {
                const auto all{state_.placed.find(base.root)};
                if (all == state_.placed.end() || base.within) { return false; }
                const auto at{joined(base.path, field)};
                bool       elsewhere{false};
                for (const auto& one : all->second) {
                    if (one.id != id) { continue; }
                    if (overlaps(one.field, at)) { return false; }
                    elsewhere = true;
                }
                return elsewhere;
            });
        });
        return ids;
    }

    // The field of a parameter of this body that `field` of what `given` lends is
    [[nodiscard]] auto field_through(const argument& given, const place_path& field)
        -> stdx::option<place_path> {
        if (!given.at) { return stdx::none; }
        auto p{*given.at};
        if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
        const auto& base{p.bases.front()};
        if (!lent_by(base) || std::ranges::count(base.path, THROUGH) != 1) { return stdx::none; }
        return joined(past(base.path, 1), field);
    }

    // Ends what the body behind `known` changes or frees by what the arguments hold
    auto apply_changes(inst_id                        inst,
                       const instance&                called,
                       const comp::signature_regions& signature,
                       std::vector<argument>&         args,
                       const body_borrows&            known,
                       bool                           later,
                       stdx::option<const loan_set&>  frame = stdx::none) -> void {
        const auto sig{&signature};
        // The field of this body's own parameter that a change goes through
        stdx::option<place_path> through;
        const auto               change{[&](u32 id, const loan_set& own) {
            // What a `dyn` holds includes where its memory came from
            if (loans_[id].source_only) { return; }
            if (later) {
                note_through(id, inst);
                later_.insert(id);
            } else {
                change_lent(inst, id, own, false, through);
            }
        }};
        const auto fields{later ? std::vector<lent_fields>{} : fields_given(*sig, args, known)};
        const auto changes{state_.changed};
        const auto before{state_.ended};
        const auto slot_of{[&](const body_borrows::held& one) {
            if (one.param >= args.size() || one.param >= sig->params.size()) { return loan_set{}; }
            const auto laid{
                lay_argument(args[one.param].loans, sig->params[one.param].regions.size())};
            return one.slot < laid.size() ? laid[one.slot] : loan_set{};
        }};
        const auto name{called.source_name.empty() ? called.symbol : called.source_name};
        const auto tell{[&](const body_borrows::held& one, std::string_view does) {
            told_.try_emplace(inst,
                              a_.comp_.located_note(*called.owner,
                                                    called.owner->uir->src_of(one.at),
                                                    fmt::format("`{}` {} it here", name, does)));
        }};
        for (const auto& one : known.changed) {
            auto ids{slot_of(one)};
            if (one.field) { ids = held_at(args[one.param], *one.field, std::move(ids)); }
            if (ids.empty()) { continue; }
            tell(one, "changes");
            auto own{all_of(args[one.param].loans)};
            if (frame) { add_loans(own, *frame); }
            for (const auto& given : fields) {
                if (given.param == one.param) {
                    std::erase_if(own, [&](u32 id) { return given.holds(id); });
                }
            }
            through = one.field ? field_through(args[one.param], *one.field) : stdx::none;
            for (const auto id : ids) {
                if (loans_[id].writable) { change(id, own); }
            }
        }
        for (const auto& given : fields) {
            settle_fields(inst, given, known, args, changes, before);
        }
        // What a frame frees is ended as it is waited for
        if (frame) { return; }
        for (const auto& one : known.released) {
            const auto ids{slot_of(one)};
            if (ids.empty()) { continue; }
            tell(one, "frees");
            const auto unless{one.on_success ? stdx::option<u32>{outcome(inst)} : stdx::none};
            if (later) {
                for (const auto id : ids) { freed_later_.insert_or_assign(id, unless); }
            } else {
                end_freed(inst, {.loans = {ids}}, false, unless);
                if (one.replaced && !args[one.param].loans.empty()) {
                    replace_freed(args[one.param].loans, one.slot, ids);
                }
            }
        }
    }

    // The slot of what a closure holds for a capture that leads to `at`, a place in the capture
    [[nodiscard]] auto captured_slot(const place_base& at) -> stdx::option<u32> {
        if (at.path.empty()) { return 0U; }
        const auto step{at.path.front()};
        const bool by_borrow{step == THROUGH || is_behind_slot(step)};
        // What a borrow in a field leads to is named by the borrow's slot as well
        if (!by_borrow) { return at.foreign ? stdx::option<u32>{} : stdx::option<u32>{0U}; }
        // A variable captured by reference comes with the borrow of it before its own slots
        const auto slot{mod_.data_of(at.root).un.aux};
        const auto env{a_.fn_ ? a_.fn_->env : stdx::none};
        const auto field{env && slot < env->fields.size() ? env->fields[slot] : stdx::none};
        const auto type{type_of(inst_ref(at.root))};
        if (!field || !type) { return slot_behind(step); }
        const auto& closure{env->type->get_data().as<types::closure_t>()};
        const auto  held{slot_count(*closure.captures[*field].storage_type)};
        const auto  own{slot_count(*type)};
        return slot_behind(step) + static_cast<u32>(held > own ? held - own : 0);
    }

    // Notes that something is changed through the borrow `id` that whoever called this lent
    auto note_through(u32 id, inst_id at, const stdx::option<place_path>& field = stdx::none)
        -> void {
        const auto& of{loans_[id].of};
        if (of.path.empty()) { return; }
        if (loans_[id].region) {
            note_held(own_borrows_.changed, of.root, of.path.front(), at, field);
            note_change(of.root, of.path.front());
        } else if (const auto capture{capture_of(loans_[id])}) {
            if (const auto slot{captured_slot(of)}) {
                note_once(own_borrows_.ended, std::pair{*capture, *slot});
            }
        }
    }

    // Ends what was borrowed from inside what `id` lends, which something changed by it
    auto change_lent(inst_id                         at,
                     u32                             id,
                     const loan_set&                 own     = {},
                     bool                            handles = false,
                     const stdx::option<place_path>& field   = stdx::none) -> void {
        note_through(id, at, field);
        invalidate_lent(at, id, own, handles);
        // Nothing says what a region that a parameter or a capture only names leads to
        if (loans_[id].type) { return; }
        end_loans({ending_kind::INVALIDATED, at}, [&](const loan& l) {
            return l.contents && std::ranges::binary_search(l.reached_by, stands_for(id));
        });
    }

    // Whether a call whose body can't be read is taken to change all that it could
    [[nodiscard]] auto is_assumed(const instance& fn) const -> bool {
        // One analyzed in a check of a generic, or only run at compile time, tells nothing here
        if (fn.comptime_only) { return false; }
        return fn.linkage == gir::linkage::EXTERN || fn.generator || a_.comp_.in_body_of(fn);
    }

    // The loans that an argument of `type` holds to write by, but for the borrow that it is
    [[nodiscard]] auto held_to_write(const types::type& type, const argument& given) -> loan_set {
        const auto& data{type.get_data()};
        const auto  borrow{data.as_opt<types::reference>()};
        const auto  view{data.as_opt<types::slice>()};
        // A method lends its receiver, whose own type comes without the borrow
        const bool receiver{!borrow && !view && given.loans.size() == slot_count(type) + 1};
        if ((!borrow && !view && !receiver) || given.loans.empty()) {
            return written_by(type, given.loans, false);
        }
        const slot_loans behind{given.loans.begin() + 1, given.loans.end()};
        return written_by(borrow ? borrow->underlying
                          : view ? view->underlying
                                 : type,
                          behind,
                          false);
    }

    // A frame given to a call may run there, and once handed over it may run with any other
    auto run_later(inst_id inst, const std::vector<argument>& args) -> void {
        if (later_.empty()) { return; }
        for (usize i{0}; i < args.size(); ++i) {
            const auto own{all_of(args[i].loans)};
            for (const auto id : own) {
                if (!later_.contains(id)) { continue; }
                invalidate_lent(inst, id, own);
                for (usize k{0}; k < args.size(); ++k) {
                    if (k == i || !args[k].at) { continue; }
                    for (const auto& base : args[k].at->bases) {
                        note_once(state_.running[id].with, base.root);
                        add_loans(state_.running[id].own, own);
                    }
                }
            }
            if (args[i].at) { run_others(inst, args[i].at); }
        }
    }

    // Ends what the frames running with the value at `with` may change, or any of them
    auto run_others(inst_id inst, const stdx::option<lent_place>& with) -> void {
        for (const auto& [id, frame] : ankerl::unordered_dense::map{state_.running}) {
            const bool runs{!with || std::ranges::any_of(with->bases, [&](const auto& base) {
                return std::ranges::contains(frame.with, base.root);
            })};
            if (runs) { invalidate_lent(inst, id, frame.own); }
        }
    }

    // Ends what was read of each field that `freed` may be from, which is one allocation each
    auto end_owned(inst_id at, const loan_set& freed, stdx::option<u32> unless) -> void {
        loan_set gone;
        for (const auto& one : owned_twins_) {
            if (!std::ranges::binary_search(freed, one.twin)) { continue; }
            for (const auto& other : owned_twins_) {
                const bool same{stands_for(other.twin) == stands_for(one.twin) &&
                                overlaps(other.field, one.field)};
                if (same) { add_loans(gone, {other.twin}); }
            }
        }
        if (gone.empty()) { return; }
        end_loans({ending_kind::FREED, at, unless}, [&](const loan& l) {
            const auto own{static_cast<u32>(&l - loans_.data())};
            return std::ranges::binary_search(gone, own) ||
                   (l.part_of && std::ranges::binary_search(gone, *l.part_of));
        });
    }

    // Ends the memory a call was given to free, under each name it has
    auto end_freed(inst_id           at,
                   const argument&   memory,
                   bool              is_known = false,
                   stdx::option<u32> unless   = stdx::none) -> void {
        if (memory.loans.empty()) { return; }
        end_owned(at, memory.loans.front(), unless);
        // However old it was as it was read, it is the same memory
        loan_set freed;
        for (const auto id : memory.loans.front()) {
            add_loans(freed, {old_.contains(id) || first_.contains(id) ? stands_for(id) : id});
        }
        loan_set ending_now;
        for (const auto id : freed) {
            const auto lent{loans_[id]};
            // What it was taken from is still there
            if (std::ranges::any_of(freed, [&](u32 other) {
                    return std::ranges::binary_search(loans_[other].sources, stands_for(id));
                })) {
                continue;
            }
            const auto type{type_of(inst_ref(lent.of.root))};
            const bool view{type && type->get_kind() == types::type_kind::SLICE};
            const auto param{lent.region ? params_.find(lent.of.root) : params_.end()};
            const auto capture{view && !lent.allocated ? capture_of(lent) : stdx::none};
            const bool given{param != params_.end() && view};
            const auto step{lent.of.path.empty() ? std::string_view{} : lent.of.path.front()};
            const bool held{param != params_.end() && !view && !lent.allocated && lent.slice &&
                            is_behind_slot(step)};
            if (given) { check_releases(at, lent.of.root, param->second, bool{unless}); }
            if (capture) { note_once(own_borrows_.freed, *capture); }
            if ((!lent.allocated && !given && !capture && !held) || lent.many ||
                (!is_known && is_among_others(id))) {
                continue;
            }
            add_loans(ending_now, {id});
        }
        // Which of several allocations it was isn't known, but what named it is gone
        if (ending_now.size() > 1) { bury(at, memory, ending_now, unless); }
        if (ending_now.size() != 1) { return; }
        const auto id{ending_now.front()};
        if (const auto& of{loans_[id].of}; freed.size() == 1 && loans_[id].region) {
            note_held(own_borrows_.released, of.root, of.path.front(), at);
            for (const auto& one : own_borrows_.released) {
                const bool same{of.root == sig_->params[one.param].inst &&
                                slot_behind(of.path.front()) == one.slot};
                if (same) { add_loans(state_.dangling, {dangling_key(one)}); }
            }
            // Where its allocator borrows from the same region, that isn't gone with the memory
            if (loans_[id].origin) {
                const auto [mark,
                            fresh]{release_marks_.try_emplace(id, static_cast<u32>(loans_.size()))};
                if (fresh) { loans_.emplace_back<loan>({.made = at, .of = {.root = at}}); }
                released_.insert_or_assign(at, mark->second);
                state_.ended.insert_or_assign(mark->second,
                                              ending{ending_kind::FREED, at, unless, true});
                return;
            }
            released_.insert_or_assign(at, id);
        }
        if (const auto lent{state_.lent.find(id)}; lent != state_.lent.end()) {
            report_lent(id, at, lent->second);
        }
        end_loans({ending_kind::FREED, at, unless}, [&](const loan& l) {
            const auto own{static_cast<u32>(&l - loans_.data())};
            // What was read of it before is the same memory
            const bool read{(old_.contains(own) || first_.contains(own)) &&
                            stands_for(own) == stands_for(id)};
            return read || own == id || own == stands_for(id) || l.part_of == stands_for(id);
        });
    }

    // Ends what the local that `memory` is holds, of `ids` that others may hold apart from it
    auto bury(inst_id at, const argument& memory, const loan_set& ids, stdx::option<u32> unless)
        -> void {
        const auto& p{memory.at};
        if (!p || p->through || p->raw || p->bases.size() != 1) { return; }
        const auto& base{p->bases.front()};
        const auto  held{held_mut(base.root)};
        const auto  slot{base.slots.empty() ? stdx::none : base.slots.front()};
        if (!base.path.empty() || !held || !slot || *slot >= held->size()) { return; }
        for (const auto id : ids) {
            if (std::erase((*held)[*slot], id) == 0) { continue; }
            auto gone{id};
            if (!buried_in_.contains(id)) {
                const auto [known, fresh]{buried_.try_emplace(id, static_cast<u32>(loans_.size()))};
                gone = known->second;
                if (fresh) {
                    auto copy{loans_[id]};
                    loans_.emplace_back(std::move(copy));
                    buried_in_.insert(gone);
                    twin_of_.try_emplace(gone, stands_for(id));
                }
            }
            add_loans((*held)[*slot], {gone});
            state_.ended.insert_or_assign(gone, ending{ending_kind::FREED, at, unless});
        }
    }

    // A function that frees what it was given has to say so
    auto check_releases(inst_id at, inst_id param, usize index, bool on_success) -> void {
        if (sig_->params[index].ends_contents || !unmarked_.insert(param).second) { return; }
        const auto name{a_.record(param).str_field()};
        const auto gives{given_type()};
        const bool tells{on_success && gives && regions_.may_fail(*gives)};
        const auto mark{tells ? "@[releases(.on_success)]" : "@[releases]"};
        auto       fixes{marking_fixes(param)};
        for (auto& fix : fixes) {
            fix.title                     = fmt::format("Mark `{}` `{}`", name, mark);
            fix.edits.front().replacement = fmt::format("{} ", mark);
        }
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(at),
            sema::error::UNMARKED_INVALIDATES,
            fmt::format("This {} `{}`, which the caller may still use, and the signature "
                        "doesn't say so; mark the parameter `{}`",
                        on_success ? "may free" : "frees",
                        name,
                        mark),
            {},
            std::move(fixes));
    }

    // Whether a local holds the loan `id` for one of several items, which may not be the one meant
    [[nodiscard]] auto is_among_others(u32 id) -> bool {
        return std::ranges::any_of(state_.held, [&](const auto& local) {
            const auto type{type_of(inst_ref(local.first))};
            for (usize s{0}; type && s < local.second.size(); ++s) {
                if (!std::ranges::binary_search(local.second[s], id)) { continue; }
                // Where a value's memory came from is more than the one piece freed
                const auto slots{regions_.slots_of(*type)};
                if (s < slots.size() && slots[s].what == comp::region_slot::kind::ORIGIN) {
                    return true;
                }
                for (const auto& [part, index] : regions_.parts_holding(*type, s)) {
                    const auto n{a_.comp_.nominal_of(*part)};
                    const bool items{n && part->get_kind() == types::type_kind::STRUCT &&
                                     index >= regions_.own_count(*n)};
                    if (items || part->get_kind() == types::type_kind::ARRAY) { return true; }
                }
            }
            return false;
        });
    }

    auto invalidate_lent(inst_id at, u32 id, const loan_set& own = {}, bool handles = true)
        -> void {
        const auto lent{loans_[id]};
        if (lent.contents || !lent.type) { return; }
        invalidate(at,
                   {.type = lent.type.get(), .bases = {lent.of}, .through = lent.through},
                   ending_kind::INVALIDATED,
                   true,
                   own,
                   handles);
    }

    // A closure's signature says nothing of its captures, so any call its body makes on one counts
    auto run_closure(inst_id at, const types::type& type, const slot_loans& loans, bool is_given)
        -> void {
        const auto [own, behind]{behind_references(type)};
        const auto closure{own->get_data().as_opt<types::closure_t>()};
        const auto fn{closure ? a_.comp_.closure_body(*own) : stdx::none};
        if (!fn || !fn->env) { return; }
        // One that is only handed on may not have been asked for yet
        if (!fn->generator && is_given && !loans.empty()) { a_.comp_.request_body(*fn); }
        const bool settled{!fn->generator && a_.comp_.settle_body(*fn)};
        if (const auto found{settled ? a_.comp_.borrows_of(*fn) : stdx::none}) {
            const body_borrows known{*found};
            apply_captures(at, type, loans, known);
            return lend_from(at, known, is_given, stdx::none, {}, captured_slots(type, loans));
        }
        if (fn->owner.get() != &a_.u_) { return; }
        const auto called{captures_called(fn->func)};
        for (const auto& [slot, lent] : captured_loans(type, loans)) {
            if (!called.contains(slot)) { continue; }
            for (const auto id : lent) { invalidate_lent(at, id); }
        }
    }

    // Ends what was borrowed from inside each mutable global that a call of `fn` may change
    auto end_reached_globals(inst_id at, instance& fn) -> void {
        ankerl::unordered_dense::set<inst_id> held;
        for (u32 id{0}; id < loans_.size(); ++id) {
            if (state_.ended.contains(id) || !in_global(loans_[id])) { continue; }
            for (const auto& place : loans_[id].places) {
                if (a_.mutable_globals_.contains(place.root)) { held.insert(place.root); }
            }
        }
        if (held.empty()) { return; }
        ankerl::unordered_dense::set<gsl::not_null<instance*>> seen{&fn};
        std::vector<gsl::not_null<instance*>>                  pending{&fn};
        while (!pending.empty()) {
            auto& next{*pending.back()};
            pending.pop_back();
            if (!a_.comp_.settle_body(next)) { continue; }
            const auto borrows{a_.comp_.borrows_of(next)};
            for (const auto symbol : borrows ? borrows->globals : std::vector<std::string_view>{}) {
                const auto root{globals_.find(symbol)};
                if (root == globals_.end() || !held.contains(root->second)) { continue; }
                note_once(own_borrows_.globals, symbol);
                const std::array bases{place_base{.root = root->second}};
                end_contents_of(at, bases, ending_kind::INVALIDATED, {});
            }
            for (const auto& call :
                 next.reach ? next.reach->calls : std::vector<body_reach::call>{}) {
                if (seen.insert(call.to).second) { pending.emplace_back(call.to); }
            }
        }
    }

    // Does what a closure's body is known to with the things it captured
    auto apply_captures(inst_id             at,
                        const types::type&  type,
                        const slot_loans&   loans,
                        const body_borrows& known) -> void {
        const auto captured{captured_slots(type, loans)};
        const auto lent_by{[&](u32 slot) {
            const auto found{captured.find(slot)};
            return found == captured.end() ? slot_loans{} : found->second;
        }};
        for (const auto& [slot, part] : known.ended) {
            const auto lent{lent_by(slot)};
            if (part >= lent.size()) { continue; }
            for (const auto id : lent[part]) { change_lent(at, id, {}, true); }
        }
        for (const auto slot : known.freed) { end_freed(at, {.loans = lent_by(slot)}); }
        for (const auto slot : known.lasting) {
            for (const auto& lent : lent_by(slot)) {
                check_given(memory::STATIC, lent, stdx::none, a_.src_of(at));
            }
        }
        for (const auto& [from, slot, into, inside, stale] : known.moved) {
            const auto to{lent_by(into)};
            const auto lent{lent_by(from)};
            if (!to.empty() && slot < lent.size()) {
                const auto given{inside ? behind(at, lent[slot], stale ? STALE_PART : u32{0})
                                        : lent[slot]};
                keep_in(at, to.front(), given);
                for (const auto id : stale ? given : loan_set{}) {
                    state_.ended.insert_or_assign(id, ending{ending_kind::INVALIDATED, at});
                }
            }
        }
        move_in_captures(captured, known);
    }

    // Has what each capture lends hold what the body moved between its fields
    auto move_in_captures(const capture_loans& captured, const body_borrows& known) -> void {
        for (const auto& [slot, lent] : captured) {
            const auto owner{body_borrows::shuffling::CAPTURED | slot};
            if (lent.empty() ||
                !std::ranges::contains(known.shuffled, owner, &body_borrows::shuffling::param)) {
                continue;
            }
            for (const auto id : lent.front()) {
                const auto of{loans_[id]};
                if (of.contents || !of.type) { continue; }
                const lent_place at{.type = of.type.get(), .bases = {of.of}, .through = of.through};
                move_between_slots({.param = owner, .at = at}, at, {}, known);
            }
        }
    }

    // Puts `given` into each place that `into` lends
    auto keep_in(inst_id at, const loan_set& into, const loan_set& given) -> void {
        for (const auto id : into) {
            const auto lent{loans_[id]};
            if (lent.contents || !lent.type) { continue; }
            const lent_place p{
                .type = lent.type.get(), .bases = {lent.of}, .through = lent.through};
            const slot_loans kept(slot_count(*p.type), given);
            check_kept(at, p, kept);
            check_captured(at, p, kept);
            keep(p, kept);
        }
    }

    // The captures of `func` that a call in its body is made on, or is given
    [[nodiscard]] auto captures_called(inst_id func) const -> ankerl::unordered_dense::set<u32> {
        ankerl::unordered_dense::set<u32>     out;
        ankerl::unordered_dense::set<inst_id> seen;
        std::vector<inst_id>                  pending{func};
        const auto                            note{[&](ref r) {
            for (auto at{as_inst(r)}; at;) {
                const auto& d{mod_.data_of(*at)};
                switch (mod_.tag_of(*at)) {
                case tag::capture:   out.insert(d.un.aux); return;
                case tag::load:
                case tag::deref:     at = as_inst(d.un.operand); break;
                case tag::field_ptr:
                case tag::field_val:
                case tag::elem_ptr:
                case tag::ref_of:    at = as_inst(*a_.record(*at).ref_field()); break;
                case tag::elem_val:  at = as_inst(d.bin.lhs); break;
                default:             return;
                }
            }
        }};
        while (!pending.empty()) {
            const auto at{pending.back()};
            pending.pop_back();
            if (!seen.insert(at).second) { continue; }
            const auto t{mod_.tag_of(at)};
            const bool calls{t == tag::call || t == tag::field_call ||
                             a_.operator_calls_.contains(at)};
            each_operand(
                at,
                [&](ref r) {
                    if (calls) { note(r); }
                    if (const auto inst{as_inst(r)}) { pending.emplace_back(*inst); }
                },
                [&](gsl::span<const inst_id> body) {
                    pending.insert(pending.end(), body.begin(), body.end());
                });
        }
        return out;
    }

    // Whether slot `slot` of argument `index` is lent for this call alone
    [[nodiscard]] static auto
    is_lent(gsl::span<const lent_argument> per_call, usize index, usize slot) -> bool {
        const auto at{std::ranges::find(per_call, index, &lent_argument::place)};
        return at != per_call.end() && std::ranges::contains(at->slots, slot);
    }

    // Whether the signature asks that what `region` borrows lives as long as the program
    [[nodiscard]] static auto lasts(const comp::signature_regions& sig, u32 region) -> bool {
        const auto end{std::ranges::find(
            sig.regions, comp::region_term::kind::STATIC, &comp::region_term::what)};
        return end != sig.regions.end() &&
               sig.flows(region, static_cast<u32>(end - sig.regions.begin()));
    }

    // What each slot of a call's result carries, once the arguments keep what `sig` says they do
    [[nodiscard]] auto passed_through(inst_id                           inst,
                                      const comp::signature_regions&    sig,
                                      const std::vector<argument>&      args,
                                      const loan_set&                   captured,
                                      stdx::option<const body_borrows&> known       = stdx::none,
                                      gsl::span<const lent_argument>    per_call    = {},
                                      stdx::option<const body_borrows&> one_of_many = stdx::none)
        -> slot_loans {
        std::vector<loan_set> by_region(sig.regions.size());
        // The memory taken from each allocator given, by its region
        std::vector<loan_set> taken(sig.regions.size());
        // What a borrow of an argument may give, which is something the argument holds
        std::vector<std::vector<std::pair<gsl::not_null<const types::type*>, loan_set>>> inside(
            sig.regions.size());
        std::vector<std::tuple<u32, usize, lent_place>> given_places;
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig.params[i]};
            const auto  laid{param.type ? lay_argument(args[i].loans, *param.type)
                                        : lay_argument(args[i].loans, param.slots.size())};
            // Lent for this call alone, so nothing it gives or keeps borrows it
            const bool own{is_lent(per_call, i, 0)};
            for (usize s{0}; s < param.regions.size(); ++s) {
                if (is_lent(per_call, i, s)) { continue; }
                const auto region{param.regions[s]};
                add_loans(by_region[region], laid[s]);
                if (s < param.slots.size() && param.slots[s].allocates && gives_memory(sig)) {
                    const auto part{static_cast<u32>((i << 8U) | s)};
                    add_loans(taken[region], allocation(inst, part, laid[s]));
                }
                if (lasts(sig, region)) {
                    check_given(memory::STATIC,
                                laid[s],
                                stdx::none,
                                args[i].written.value_or(a_.src_of(inst)));
                }
            }
            const auto reached{param.type && args[i].at ? types::pointee_of(*param.type)
                                                        : stdx::option<const types::type&>{}};
            if (own || !reached || param.type->get_kind() != types::type_kind::REFERENCE ||
                !may_own(*reached)) {
                continue;
            }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            inside[param.regions.front()].emplace_back(
                reached.get(), contents_loan(p, inst, static_cast<u32>(i), false));
            given_places.emplace_back(param.regions.front(), i, std::move(p));
        }
        // What an accessor gives of one of them, which is somewhere in it
        const auto picked{[&](u32 region, usize slot, const types::type& type) {
            stdx::option<loan_set> out;
            for (const auto& [from, i, p] : given_places) {
                if (!sig.flows(from, region) || p.raw || !has_part(*p.type, type)) { continue; }
                if (!out) { out.emplace(); }
                lent_place at{.type = &type, .bases = {}};
                for (const auto& base : p.bases) {
                    std::ranges::move(picked_from(base, *p.type, type),
                                      std::back_inserter(at.bases));
                }
                add_loans(*out,
                          contents_loan(at, inst, static_cast<u32>(((slot + 1) << 8U) | i), false));
            }
            return out;
        }};
        const auto reaching{[&](u32 wanted, const comp::region_slot& into) {
            loan_set out;
            for (u32 region{0}; region < by_region.size(); ++region) {
                if (!sig.flows(region, wanted)) { continue; }
                // What is in memory given away has a slot of its own, apart from whose memory it is
                if (into.what == comp::region_slot::kind::ORIGIN && region != wanted &&
                    sig.regions[region].what == comp::region_term::kind::HELD) {
                    continue;
                }
                add_loans(out, by_region[region]);
                if (!into.allocates) { add_loans(out, taken[region]); }
            }
            return out;
        }};

        // What one argument lends may be kept by another the call can write to
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig.params[i]};
            const bool  stores{i == 0 && sig.stores_in_self && !param.slots.empty() &&
                               param.slots.front().what == comp::region_slot::kind::BORROW};
            if (!args[i].at || param.slots.size() < 2 || (!is_writable(param) && !stores)) {
                continue;
            }
            // Nothing is written to what a trait object holds
            if (param.slots[1].what == comp::region_slot::kind::OBJECT) { continue; }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            slot_loans kept;
            for (usize s{1}; s < param.regions.size(); ++s) {
                kept.emplace_back(reaching(param.regions[s], param.slots[s]));
                add_loans(kept.back(), held_inside(sig, inside, param.regions[s], [](const auto&) {
                              return false;
                          }));
            }
            if (kept.size() != slot_count(*p.type)) { continue; }
            // What only this argument brings is there already, whichever of several values it is
            auto       brought{kept};
            const auto own{lay_argument(args[i].loans, param.regions.size())};
            const bool apart{keeps_apart(inst, i)};
            for (usize s{0}; s < brought.size(); ++s) {
                std::erase_if(brought[s], [&](u32 id) {
                    // The signature may say that one of its own could go where another is
                    const bool there{apart ? holds({own.begin() + 1, own.end()}, id)
                                           : std::ranges::binary_search(own[s + 1], id)};
                    if (!there) { return false; }
                    for (usize k{0}; k < args.size(); ++k) {
                        const bool also{std::ranges::any_of(args[k].loans, [&](const auto& slot) {
                            return std::ranges::binary_search(slot, id);
                        })};
                        if (k != i && also) { return false; }
                    }
                    return true;
                });
            }
            check_kept(inst, p, brought);
            check_captured(inst, p, brought);
            keep(p, brought);
            if (stores) { share(p, kept); }
        }

        slot_loans result;
        // A call such as `.init(x)` gets its type from where it goes
        const auto given{sig.result_type};
        for (usize s{0}; s < sig.result.size(); ++s) {
            using kind = comp::region_term::kind;
            auto&      slot{result.emplace_back()};
            const auto what{sig.result_terms[s].what};
            // One that refers to the very type of an argument is that argument again
            stdx::option<const types::type&> to;
            if (given && s < slot_count(*given)) {
                to = types::pointee_of(*regions_.parts_holding(*given, s).back().first);
            }
            const bool worked_out{known && s < known->returned.size() &&
                                  (what == kind::UNWRITTEN || what == kind::LOST)};
            // What an impl for many types gives of an `I.Item` shows only in the body for this one
            const bool narrowed{one_of_many && (what == kind::HELD || what == kind::LOST) &&
                                s < one_of_many->returned.size() && !sig.result_slots[s].allocates};
            for (const auto region : worked_out ? known->returned[s]
                                     : narrowed ? one_of_many->returned[s]
                                                : sig.result[s]) {
                add_loans(slot, reaching(region, sig.result_slots[s]));
                // An allocator borrows only where the one it stands for is
                if (sig.result_slots[s].allocates) {
                    for (const auto id : slot) {
                        if (loans_[id].made == inst) { loans_[id].origin = true; }
                    }
                    continue;
                }
                const auto whole{[&](const types::type& type) {
                    return (to && types::is_same_unqualified(type, *to)) ||
                           (given && s < slot_count(*given) && regions_.refers_to(*given, s, type));
                }};
                const auto part{to ? picked(region, s, *to) : stdx::none};
                add_loans(slot, part ? *part : held_inside(sig, inside, region, whole));
            }
            if (what == kind::STATIC && to && sig.result_slots[s].is_mutable) {
                add_loans(slot, {static_loan(inst, static_cast<u32>(s), *to)});
            }
            if (what == kind::UNWRITTEN || what == kind::LOST) { add_loans(slot, captured); }
            if (what == kind::ORIGIN) { add_loans(slot, sources_in(captured)); }
        }
        return result;
    }

    // A borrow to write of something that lasts as long as the program, whatever it is
    [[nodiscard]] auto static_loan(inst_id at, u32 slot, const types::type& type) -> u32 {
        const auto key{(u64{std::to_underlying(at)} << 32U) | STATIC_RESULT | slot};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            statics_.insert(at);
            loans_.emplace_back<loan>(
                {.made = at, .of = {.root = at, .path = {THROUGH}}, .through = true, .type = type});
        }
        return known->second;
    }

    // Puts `kept` in the memory that the value at `p` was made with, where its other handles see it
    auto share(const lent_place& p, const slot_loans& kept) -> void {
        const auto slots{regions_.slots_of(*p.type)};
        const auto held{loans_at(p)};
        for (usize s{0}; s < slots.size() && s < held.size(); ++s) {
            if (slots[s].what != comp::region_slot::kind::ORIGIN) { continue; }
            for (const auto id : held[s]) {
                if (!loans_[id].allocated) { continue; }
                auto& shared{state_.held[loans_[id].made]};
                if (shared.empty()) { shared.resize(1); }
                for (const auto& slot : kept) { add_loans(shared.front(), slot); }
                shares_ = true;
            }
        }
    }

    // What other handles put in the memory that the value at `p`, of these `loans`, was made with
    auto add_shared(const types::type& type, slot_loans& loans) -> void {
        const auto n{a_.comp_.nominal_of(type)};
        if (!shares_ || !n) { return; }
        const auto own{regions_.own_count(*n)};
        const auto slots{regions_.slots_of(type)};
        loan_set   shared;
        for (usize s{0}; s < own && s < loans.size(); ++s) {
            if (slots[s].what != comp::region_slot::kind::ORIGIN) { continue; }
            for (const auto id : loans[s]) {
                const auto found{loans_[id].allocated ? state_.held.find(loans_[id].made)
                                                      : state_.held.end()};
                if (found == state_.held.end() || found->second.empty()) { continue; }
                add_loans(shared, found->second.front());
            }
        }
        for (usize s{own}; s < loans.size(); ++s) { add_loans(loans[s], shared); }
    }

    // Whether a call may give or keep memory, which anything but an allocator itself may be
    [[nodiscard]] static auto gives_memory(const comp::signature_regions& sig) -> bool {
        const auto holds{[](const comp::region_slot& slot) { return !slot.allocates; }};
        return std::ranges::any_of(sig.result_slots, holds) ||
               std::ranges::any_of(sig.params, [&](const auto& param) {
                   return param.slots.size() > 1 && is_writable(param) &&
                          std::ranges::any_of(gsl::span{param.slots}.subspan(1), holds);
               });
    }

    // The loans of what arguments hold that `region` may borrow, but for one that is a `same`
    template <typename Inside, typename Same>
    [[nodiscard]] static auto held_inside(const comp::signature_regions& sig,
                                          const Inside&                  inside,
                                          u32                            region,
                                          const Same&                    same) -> loan_set {
        loan_set out;
        for (u32 from{0}; from < inside.size(); ++from) {
            if (!sig.flows(from, region)) { continue; }
            for (const auto& [type, loans] : inside[from]) {
                if (same(*type)) { continue; }
                add_loans(out, loans);
            }
        }
        return out;
    }

    // What is at `p` as the one argument of the method `item` calls on it
    [[nodiscard]] auto receiver_at(inst_id item, const lent_place& p) -> std::vector<argument> {
        std::vector<argument> args;
        const bool            refers{p.type->get_kind() == types::type_kind::REFERENCE};
        args.emplace_back<argument>({.loans = refers ? loans_at(p) : borrowed(item, p), .at = p});
        return args;
    }

    // Ends what the `view` that `user` runs on `object` changes, as calling it by name would
    auto run_view(inst_id user, ref object) -> void {
        const auto view{a_.callees_.find(user)};
        if (view == a_.callees_.end() || !a_.viewed_.contains(user)) { return; }
        const auto p{place_of(object)};
        const auto sig{signature_for(*view->second)};
        if (!p || !sig || sig->params.size() != 1) { return; }
        auto args{receiver_at(user, *p)};
        change_held(now_, object, *view->second, sig, args, {}, 1);
    }

    // What the iterator at `p` gives through `next`, whose `Option` has the item's own slots
    [[nodiscard]] auto item_from(inst_id item, const lent_place& p) -> stdx::option<slot_loans> {
        const auto next{a_.callees_.find(item)};
        const auto sig{next == a_.callees_.end() ? stdx::none : signature_for(*next->second)};
        if (!sig || sig->params.size() != 1) { return stdx::none; }
        const auto args{receiver_at(item, p)};
        auto       given{passed_through(item, *sig, args, {})};
        lead_on(item, *next->second, args, stdx::none, given);
        for (const auto which : frames_in(all_of(args.front().loans))) {
            add_given(given, led_by(item, deferred_[which], false));
        }
        if (sig->is_disjoint) { split(item, given); }
        return given;
    }

    // The slice that the `view` of what is at `p` gave `user`, as a temporary, else `p` itself
    [[nodiscard]] auto viewed_place(inst_id user, stdx::option<lent_place> p)
        -> stdx::option<lent_place> {
        const auto seen{a_.viewed_.find(user)};
        if (!p || seen == a_.viewed_.end()) { return p; }
        const auto& slice{*seen->second};
        auto        given{item_from(user, *p)};
        const auto  count{slot_count(slice)};
        made_.insert_or_assign(user,
                               given ? adapt(std::move(*given), count)
                                     : slot_loans(count, all_of(loans_at(*p))));
        std::vector<stdx::option<u32>> slots;
        for (u32 i{0}; i < count; ++i) { slots.emplace_back(i); }
        lent_place view{.type = &slice, .bases = {{.root = user, .slots = std::move(slots)}}};
        // Its items lie in what is viewed, by whichever view they are reached
        for (auto& base : p->bases) {
            base.path.emplace_back(VIEWED);
            base.slots.assign(count, stdx::none);
            view.bases.emplace_back(std::move(base));
        }
        return view;
    }

    // Puts what a pack was given together, as its parameter has all of their slots
    static auto gather_packs(const instance& fn, std::vector<argument>& args) -> void {
        for (usize i{0}; i < fn.bindings.size(); ++i) {
            const auto size{fn.bindings[i].pack_size};
            if (!size) { continue; }
            const auto held{std::min(i, args.size())};
            const auto last{std::min(held + *size, args.size())};
            argument   all;
            for (usize k{held}; k < last; ++k) {
                std::ranges::move(args[k].loans, std::back_inserter(all.loans));
            }
            const auto at{args.begin() + static_cast<isize>(held)};
            args.insert(args.erase(at, at + static_cast<isize>(last - held)), std::move(all));
        }
    }

    [[nodiscard]] auto lay_argument(const slot_loans& loans, const types::type& type)
        -> slot_loans {
        const auto borrow{type.get_data().as_opt<types::reference>()};
        if (borrow && borrow->underlying.get_kind() == types::type_kind::DYN) {
            return adapt_to(loans, type);
        }
        return lay_argument(loans, slot_count(type));
    }

    // Whether the body that a call at `inst` runs leaves each borrow of argument `i` where it is
    [[nodiscard]] auto keeps_apart(inst_id inst, usize i) const -> bool {
        const auto called{a_.callees_.find(inst)};
        const auto found{called == a_.callees_.end() ? stdx::none
                                                     : a_.comp_.borrows_of(*called->second)};
        return found && !std::ranges::contains(found->mixed, static_cast<u32>(i));
    }

    // An argument's loans for a parameter of `count` slots, those it has no slot for on the last
    [[nodiscard]] static auto lay_argument(const slot_loans& loans, usize count) -> slot_loans {
        if (loans.size() <= count || count == 0) { return adapt(loans, count); }
        slot_loans out{loans.begin(), loans.begin() + static_cast<isize>(count)};
        for (usize i{count}; i < loans.size(); ++i) { add_loans(out.back(), loans[i]); }
        return out;
    }

    // Whether a call may write what the parameter borrows, as through `&mut`
    [[nodiscard]] static auto is_writable(const comp::signature_regions::parameter& param) -> bool {
        const auto& slot{param.slots.front()};
        return slot.what == comp::region_slot::kind::BORROW && slot.is_mutable;
    }

    // A call that made a frame, whose body runs only once the frame does
    struct deferred_call {
        gsl::not_null<instance*>                      fn;
        gsl::not_null<const comp::signature_regions*> sig;
        std::vector<argument>                         args;
        capture_loans                                 captured;
        inst_id                                       at;
        // The loan that stands for the frame, which whatever holds the frame holds as well
        u32 frame{0};
        // What it may hold on to once it ran
        loan_set held{};
    };

    // Puts off what the body of the frame that `result` is does with what it was given
    auto defer(inst_id                        inst,
               instance&                      called,
               const comp::signature_regions& sig,
               const std::vector<argument>&   args,
               ref                            callee,
               slot_loans&                    result) -> void {
        // With no body to go by, it may hold anything of what it was given from the start
        if (a_.comp_.in_body_of(called) || !a_.comp_.settle_body(called) ||
            !a_.comp_.borrows_of(called)) {
            return;
        }
        for (auto& slot : result) {
            std::erase_if(slot, [&](u32 id) {
                return loans_[id].contents && !loans_[id].allocated && loans_[id].made == inst;
            });
        }
        if (result.empty()) { return; }
        const auto known{std::ranges::find(deferred_, inst, &deferred_call::at)};
        const auto frame{known == deferred_.end() ? static_cast<u32>(loans_.size()) : known->frame};
        if (known == deferred_.end()) {
            loans_.emplace_back<loan>({.made        = inst,
                                       .of          = {.root = inst},
                                       .through     = true,
                                       .writable    = false,
                                       .source_only = true});
            frames_.insert(frame);
        }
        for (auto& slot : result) { add_loans(slot, {frame}); }
        deferred_call made{.fn       = &called,
                           .sig      = &sig,
                           .args     = args,
                           .captured = called.env ? captured_by(inst, callee) : capture_loans{},
                           .at       = inst,
                           .frame    = frame};
        if (known == deferred_.end()) {
            deferred_.emplace_back(std::move(made));
        } else {
            *known = std::move(made);
        }
    }

    // Whether dropping the frame of `run` uses what it holds, by a `defer` or a drop of its own
    [[nodiscard]] auto cancels_with_held(const deferred_call& run) const -> bool {
        const auto found{a_.comp_.borrows_of(*run.fn)};
        return !found || found->cancels_with_held;
    }

    [[nodiscard]] auto holds_frame_of(const loan_set& loans, usize which) const -> bool {
        const auto frame{deferred_[which].frame};
        return std::ranges::any_of(loans,
                                   [&](u32 id) { return id == frame || stands_for(id) == frame; });
    }

    // The deferred calls whose frame a value holding `loans` may hold
    [[nodiscard]] auto frames_in(const loan_set& loans) const -> std::vector<usize> {
        std::vector<usize> out;
        for (usize i{0}; i < deferred_.size(); ++i) {
            if (holds_frame_of(loans, i)) { out.emplace_back(i); }
        }
        return out;
    }

    // Has the body behind a frame, which something that holds `own` runs at `at`, do what it does
    auto run_frame(inst_id at, usize which, const loan_set& own) -> void {
        auto       run{deferred_[which]};
        const auto found{a_.comp_.borrows_of(*run.fn)};
        if (!found) { return; }
        const body_borrows known{*found};
        for (const auto& arg : run.args) {
            for (const auto id : all_of(arg.loans)) {
                if (later_.contains(id)) { invalidate_lent(at, id, own); }
            }
        }
        if (run.args.size() == run.sig->params.size()) {
            apply_changes(at, *run.fn, *run.sig, run.args, known, false, own);
        }
        store_led(at, known, run.args, run.captured);
    }

    // What a frame gives leads to behind what it was given, or else what it holds once it ran
    [[nodiscard]] auto led_by(inst_id at, const deferred_call& run, bool in_frame) -> slot_loans {
        slot_loans out(in_frame ? 1 : slot_count(*run.fn->generator->yields));
        const auto found{a_.comp_.borrows_of(*run.fn)};
        if (!found) { return out; }
        const auto leads{found->leads};
        for (const auto& one : leads) {
            if (one.into || (one.slot == body_borrows::leading::IN_FRAME) != in_frame) { continue; }
            const auto slot{in_frame ? 0U : one.slot};
            if (slot >= out.size()) { continue; }
            add_loans(
                out[slot],
                behind(at, led_from(one, run.args, run.captured), in_frame ? FRAME_PART : u32{0}));
        }
        return out;
    }

    // Adds to `result` what a frame gives, wherever in it that may be where it is only a part of it
    static auto add_given(slot_loans& result, const slot_loans& given) -> void {
        for (usize s{0}; s < result.size(); ++s) {
            add_loans(result[s], result.size() == given.size() ? given[s] : all_of(given));
        }
    }

    // Whether a value of `type` may hold a frame that hasn't run yet, or is known as a `dyn` alone
    [[nodiscard]] auto holds_frame(const types::type& type) -> bool {
        const auto known{frame_types_.find(&type)};
        if (known != frame_types_.end()) { return known->second; }
        bool                                                            found{false};
        std::vector<gsl::not_null<const types::type*>>                  pending{&type};
        ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
        while (!found && !pending.empty()) {
            const auto at{pending.back()};
            pending.pop_back();
            if (!seen.insert(at).second) { continue; }
            const auto& data{at->get_data()};
            const auto  fields{[&](const auto& all) {
                for (const auto field : all) {
                    if (field) { pending.emplace_back(field.get()); }
                }
            }};
            found = at->get_kind() == types::type_kind::FRAME ||
                    at->get_kind() == types::type_kind::DYN;
            if (const auto closure{data.as_opt<types::closure_t>()}) {
                for (const auto& capture : closure->captures) {
                    pending.emplace_back(capture.storage_type.get());
                }
            }
            // A generic closure's captures are kept behind it
            if (const auto generic{a_.comp_.closure_generic(*at)}; generic && generic->env) {
                pending.emplace_back(generic->env->type.get());
            }
            if (const auto to{types::pointee_of(*at)}) { pending.emplace_back(to.raw()); }
            if (const auto array{data.as_opt<types::array>()}) {
                pending.emplace_back(&array->underlying);
            } else if (const auto view{data.as_opt<types::slice>()}) {
                pending.emplace_back(&view->underlying);
            } else if (const auto st{data.as_opt<types::struct_t>()}) {
                fields(st->fields);
            } else if (const auto un{data.as_opt<types::union_t>()}) {
                fields(un->fields);
            }
        }
        frame_types_.insert_or_assign(&type, found);
        return found;
    }

    // Runs the frames that a call at `inst` is given, which each may hold on to what they reach
    auto run_frames(inst_id inst, ref callee, std::vector<argument>& args) -> void {
        if (deferred_.empty()) { return; }
        loan_set   own;
        const auto closure{type_of(callee)};
        if (closure && holds_frame(*closure)) { own = all_of(loans_of(callee)); }
        for (const auto& arg : args) {
            if (arg.at && holds_frame(*arg.at->type)) { add_loans(own, all_of(arg.loans)); }
        }
        const auto frames{frames_in(own)};
        run_together(inst, frames, own);
        for (const auto which : frames) {
            note_once(ran_, which);
            const auto& held{deferred_[which].held};
            for (auto& arg : args) {
                for (auto& slot : arg.loans) {
                    if (holds_frame_of(slot, which)) { add_loans(slot, held); }
                }
            }
        }
    }

    // Runs each of `frames`, which whatever holds `own` may go back and forth between
    auto run_together(inst_id at, gsl::span<const usize> frames, const loan_set& own) -> void {
        const bool        alone{frames.size() == 1};
        const auto        started{[&](usize which) {
            return std::ranges::any_of(deferred_[which].held,
                                       [&](u32 id) { return std::ranges::binary_search(own, id); });
        }};
        std::vector<bool> ran;
        for (const auto which : frames) { ran.emplace_back(started(which)); }
        for (usize turn{0}; turn < (alone ? 1UZ : 2UZ); ++turn) {
            for (usize i{0}; i < frames.size(); ++i) {
                auto& run{deferred_[frames[i]]};
                if (ran[i] && !alone) { use(at, run.held); }
                auto mine{alone ? own : run.held};
                add_loans(mine, run.held);
                for (const auto& arg : run.args) { add_loans(mine, all_of(arg.loans)); }
                run_frame(at, frames[i], mine);
                if (!ran[i] || alone) {
                    run.held = all_of(led_by(run.at, deferred_call{run}, true));
                    ran[i]   = true;
                }
            }
        }
        for (const auto which : frames) { hold_in_frame(which); }
    }

    // Has whatever holds a frame that ran hold what the frame does as well
    auto hold_in_frame(usize which) -> void {
        const auto& held{deferred_[which].held};
        if (held.empty()) { return; }
        for (auto& [local, slots] : state_.held) {
            for (u32 s{0}; s < slots.size(); ++s) {
                if (!holds_frame_of(slots[s], which)) { continue; }
                for (const auto id : held) { unplace(local, s, id); }
                add_loans(slots[s], held);
            }
        }
    }

    // Tells that what this holds now is held while others run
    auto suspend() -> void {
        for (const auto& [local, slots] : state_.held) {
            for (const auto id : all_of(slots)) {
                if (loans_[id].contents) { add_loans(state_.crossed, {id}); }
            }
        }
    }

    // Tells of the frames in what is `given` back, which whoever called this goes on to run
    auto note_frames(const slot_loans& given) -> void {
        for (const auto which : frames_in(all_of(given))) {
            const auto found{a_.comp_.borrows_of(*deferred_[which].fn)};
            const auto leads{found ? found->leads : std::vector<body_borrows::leading>{}};
            for (const auto& one : leads) {
                if (one.into) { continue; }
                for (const auto id :
                     led_from(one, deferred_[which].args, deferred_[which].captured)) {
                    const auto& of{loans_[id].of};
                    const auto  param{params_.find(of.root)};
                    if (!loans_[id].region || param == params_.end() || of.path.empty()) {
                        continue;
                    }
                    for (u32 s{0}; s < given.size(); ++s) {
                        if (!std::ranges::binary_search(given[s], id)) { continue; }
                        note_once(own_borrows_.leads,
                                  {.of_capture = false,
                                   .from       = {static_cast<u32>(param->second),
                                                  slot_behind(of.path.front())},
                                   .into       = stdx::none,
                                   .slot       = s});
                    }
                }
            }
        }
    }

    // Adds what a call's `result` and arguments lead to behind a borrow, which its body tells
    auto lead_on(inst_id                      at,
                 instance&                    called,
                 const std::vector<argument>& args,
                 stdx::option<ref>            callee,
                 slot_loans&                  result) -> void {
        const auto lends{[&](const slot_loans& loans) {
            return std::ranges::any_of(all_of(loans), [&](u32 id) { return !loans_[id].contents; });
        }};
        const bool captures{called.env && callee &&
                            lends(callee_loans(at, *callee, calls_field(at)))};
        if (called.generator || a_.comp_.in_body_of(called) ||
            (!captures && std::ranges::none_of(args, lends, &argument::loans)) ||
            !a_.comp_.settle_body(called)) {
            return;
        }
        const auto found{a_.comp_.borrows_of(called)};
        if (!found || found->leads.empty()) { return; }

        // Settling another body may move what this one found
        const auto leads{found->leads};
        const auto captured{captures ? captured_by(at, *callee) : capture_loans{}};
        for (const auto& one : leads) {
            if (one.into || one.slot >= result.size()) { continue; }
            const auto inside{behind(at, led_from(one, args, captured))};
            for (const auto id : inside) {
                const bool there{std::ranges::binary_search(result[one.slot], id) &&
                                 !is_placed(state_, at, one.slot, id)};
                if (one.field && !there) {
                    place_loan(state_, at, {.slot = one.slot, .id = id, .field = *one.field});
                } else {
                    unplace(at, one.slot, id);
                }
            }
            add_loans(result[one.slot], inside);
        }
        store_led(at, body_borrows{*found}, args, captured);
    }

    // The borrows that `one` says something lies behind, of those a call was given
    [[nodiscard]] auto led_from(const body_borrows::leading& one,
                                const std::vector<argument>& args,
                                const capture_loans&         captured) const -> loan_set {
        const auto [index, slot]{one.from};
        loan_set borrows;
        if (one.of_capture) {
            const auto held{captured.find(index)};
            if (held != captured.end() && slot < held->second.size()) {
                borrows = held->second[slot];
            }
        } else if (index < args.size() && slot < args[index].loans.size()) {
            borrows = args[index].loans[slot];
        }
        // What is in a field already isn't what the borrow beside it leads to
        if (one.into && one.field) {
            std::erase_if(borrows, [&](u32 id) { return loans_[id].contents; });
        }
        return borrows;
    }

    [[nodiscard]] auto captured_by(inst_id inst, ref callee) -> capture_loans {
        const auto run{closure_called(inst, callee)};
        return run.type ? captured_slots(*run.type, run.loans) : capture_loans{};
    }

    // Has the arguments hold what a call stored in them
    auto store_led(inst_id                      at,
                   const body_borrows&          known,
                   const std::vector<argument>& args,
                   const capture_loans&         captured) -> void {
        for (const auto& one : known.leads) {
            if (!one.into) { continue; }
            // What the body changed after it stored it is of no use to anyone
            const bool stale{one.field && std::ranges::any_of(known.stale, [&](const auto& left) {
                                 return left.first == one.into->first &&
                                        covers(left.second, *one.field);
                             })};
            const auto inside{
                behind(at, led_from(one, args, captured), stale ? STALE_PART : u32{0})};
            if (inside.empty()) { continue; }
            const auto index{one.from.first};
            const auto [keeper, into]{*one.into};
            // With no field to tell it from, what it kept in the same argument was there already
            const bool same{!one.of_capture && keeper == index};
            if ((same && !one.field) || keeper >= args.size() || into == 0 || !args[keeper].at) {
                continue;
            }
            auto p{*args[keeper].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            const auto& slots{p.bases.front().slots};
            const auto  to{into - 1 < slots.size() ? slots[into - 1] : stdx::option<u32>{}};
            auto        at_field{one.field ? place_at(p, *one.field) : stdx::none};
            const auto  own{at_field ? at_field->bases.front().slots
                                     : std::vector<stdx::option<u32>>{}};
            const auto  slot{std::ranges::find(own, to)};
            if (to && slot != own.end()) {
                slot_loans kept(static_cast<usize>(slot - own.begin()) + 1);
                kept.back() = inside;
                keep(*at_field, kept);
            } else {
                for (auto& base : p.bases) {
                    base.slots = {into - 1 < base.slots.size() ? base.slots[into - 1]
                                                               : stdx::option<u32>{}};
                    if (one.field) { base.path = joined(base.path, *one.field); }
                }
                keep(p, {inside});
            }
            for (const auto id : inside) {
                if (stale) {
                    state_.ended.insert_or_assign(id, ending{ending_kind::INVALIDATED, at});
                }
            }
        }
    }

    // Lends, at `at`, what lies inside what each of `borrows` lends
    [[nodiscard]] auto behind(inst_id at, const loan_set& borrows, u32 apart = 0) -> loan_set {
        const u32 BEHIND_PART{(1U << 15U) | apart};
        loan_set  out;
        for (const auto id : borrows) {
            const auto lent{loans_[id]};
            if (lent.contents) {
                add_loans(out, {id});
                continue;
            }
            if (lent.type && !may_own(*lent.type)) { continue; }
            const auto  part{behind_parts_.try_emplace(id, static_cast<u32>(behind_parts_.size()))
                                 .first->second};
            const auto& type{lent.type ? *lent.type : a_.builtin(types::type_kind::VOID_)};
            // The borrow it is reached by is what tells of a change where its type isn't known
            const lent_place inside{
                .type = &type, .bases = {lent.of}, .via = {{id}}, .through = true};
            add_loans(out, contents_loan(inside, at, BEHIND_PART | part, false));
        }
        return out;
    }

    // Adds `loans` to what `p` holds, wherever it may be
    auto keep(const lent_place& p, const slot_loans& loans) -> void {
        note_stored(p, loans);
        for (const auto& base : p.bases) {
            if (is_renamed(p, base)) { continue; }
            const auto param{lent_by(base)};
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                // What another field of it was given holding is in this one from now on as well
                const bool moved{param && std::ranges::any_of(loans[i], [&](u32 id) {
                                     const auto from{first_from(id)};
                                     return from && from->first == *param;
                                 })};
                if (moved || from_same_capture(base, loans[i])) {
                    if (auto own{owner_of(base)}) {
                        note_once(own_borrows_.shuffled,
                                  body_borrows::shuffling{.param = own->first,
                                                          .from  = {},
                                                          .to    = std::move(own->second)});
                    }
                }
                if (base.slots[i]) { add_held(base, *base.slots[i], loans[i]); }
            }
        }
    }

    // What `while (x) |v|` unwraps
    [[nodiscard]] auto tested_value(gsl::span<const inst_id> cond) const -> ref {
        return mod_.data_of(cond.back()).un.operand;
    }

    // Goes on from `in` where the condition `cond` of a loop turned out `held`
    [[nodiscard]] auto assuming(flow_state in, gsl::span<const inst_id> cond, bool held)
        -> flow_state {
        if (!in || cond.empty()) { return in; }
        state_ = std::move(*in);
        assume(tested_value(cond), held);
        return std::move(state_);
    }

    [[nodiscard]] auto loop(inst_id inst) -> bool {
        auto rec{a_.record(inst)};
        rec.skip_str();
        const auto loop_flags{rec.u32_field()};
        const auto cond{rec.body_field()};
        const auto body{rec.body_field()};
        const auto cont{rec.body_field()};
        const auto else_body{rec.body_field()};
        const bool has_cond{(loop_flags & flags::HAS_COND) != 0};
        const bool do_while{(loop_flags & flags::DO_WHILE) != 0};
        const bool unwraps{(loop_flags & flags::UNWRAPS) != 0};

        const flow_state in{std::move(state_)};
        flow_state       head{in};
        flow_state       tested;
        targets_.emplace_back<jump_target>({inst, open_.size()});
        loan_set waited;
        // Each turn only adds loans and endings, of which a body makes so many
        while (true) {
            const auto lost{lost_verdicts_.size()};
            auto       state{head};
            if (state) { state->waited.clear(); }
            if (has_cond && !do_while) { tested = state = walk(cond, std::move(state)).state; }
            if (unwraps) { captured_from_.emplace_back<capture_source>({{tested_value(cond)}}); }
            if (has_cond && !do_while) { state = assuming(std::move(state), cond, true); }
            state = walk(body, std::move(state)).state;
            if (unwraps) { captured_from_.pop_back(); }
            state = walk(cont, merge(std::move(state), take(repeats_, inst).state)).state;
            if (has_cond && do_while) {
                tested = state = walk(cond, std::move(state)).state;
                state          = assuming(std::move(state), cond, true);
            }
            settle(state);
            waited = state ? state->waited : loan_set{};
            auto next{merge(head, state)};
            if (next == head && lost == lost_verdicts_.size()) { break; }
            head = std::move(next);
        }
        targets_.pop_back();

        // One that takes every handle there is and waits for each has waited for all of them
        if (unwraps && tested) {
            state_ = std::move(*tested);
            end_lending(shared_by(waited, all_of(loans_of(tested_value(cond)))));
            tested = std::move(state_);
        }
        if (unwraps) { captured_from_.emplace_back<capture_source>({{tested_value(cond)}}); }
        tested = has_cond ? assuming(std::move(tested), cond, false) : stdx::none;
        auto out{has_cond ? walk(else_body, tested) : walked{}};
        if (unwraps) { captured_from_.pop_back(); }
        return arrive(inst, {std::move(out), take(breaks_, inst)});
    }

    // Whether a loop reaches every item of `over[index]`, as it stops at the end of the shortest
    [[nodiscard]] auto walks_all(std::span<const ref> over, usize index) -> bool {
        const auto length{[&](ref r) -> stdx::option<usize> {
            const auto type{type_of(r)};
            const auto array{type ? type->get_data().as_opt<types::array>() : stdx::none};
            if (!array) { return stdx::none; }
            const auto known{analyzer::known_length(array->len)};
            return known ? stdx::option<usize>{*known} : stdx::none;
        }};
        const auto own{length(over[index])};
        for (usize i{0}; i < over.size(); ++i) {
            if (i == index) { continue; }
            const auto range{as_inst(over[i])};
            if (range && mod_.tag_of(*range) == tag::range) {
                auto rec{a_.record(*range)};
                rec.skip_ref();
                if (!rec.ref_field()) { continue; }
            }
            const auto beside{length(over[i])};
            if (!own || !beside || *beside < *own) { return false; }
        }
        return true;
    }

    [[nodiscard]] auto for_loop(inst_id inst) -> bool {
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        const auto                         iterables{rec.refs_field()};
        const auto                         body{rec.body_field()};
        const auto                         else_body{rec.body_field()};
        const auto                         cursors{rec.body_field()};
        loan_set                           drained;
        std::vector<stdx::option<inst_id>> items;
        for (usize taken{1}; const auto walked_over : iterables) {
            const auto range{as_inst(walked_over)};
            const bool named{(!range || mod_.tag_of(*range) != tag::range) &&
                             taken < cursors.size()};
            items.emplace_back(named ? stdx::option<inst_id>{cursors[taken]} : stdx::none);
            if (named) { taken += 2; }
        }
        slot_loans              walked_loans;
        std::vector<slot_loans> resumed;
        for (usize i{0}; i < iterables.size(); ++i) {
            auto loans{use_value(inst, iterables[i])};
            // The slice a `view` gave is what each turn reads
            if (items[i] && a_.viewed_.contains(*items[i])) {
                run_view(*items[i], iterables[i]);
                if (const auto view{viewed_place(*items[i], place_of(iterables[i]))}) {
                    loans = loans_at(*view);
                    use(inst, loans);
                }
            }
            const auto type{type_of(iterables[i])};
            const auto of{type ? types::pointee_of(*type) : stdx::none};
            const auto kind{type ? (of ? *of : *type).get_kind() : types::type_kind::VOID_};
            const bool items_only{kind == types::type_kind::ARRAY ||
                                  kind == types::type_kind::SLICE ||
                                  (items[i] && a_.viewed_.contains(*items[i]))};
            if (!items_only) { resumed.emplace_back(loans); }
            if (walks_all(iterables, i)) { add_loans(drained, all_of(loans)); }
            std::ranges::move(std::move(loans), std::back_inserter(walked_loans));
        }

        // A generator holds what it is suspended with from its first turn on
        loan_set run_on;
        for (const auto& walks : resumed) { add_loans(run_on, all_of(walks)); }
        const auto frames{frames_in(run_on)};
        run_together(inst, frames, run_on);
        for (const auto which : frames) { walked_loans.emplace_back(deferred_[which].held); }

        // What it walks over again may be with threads that an earlier run gave it to
        for (usize i{0}; i < iterables.size(); ++i) {
            const auto type{type_of(iterables[i])};
            if (type) { touch_held(inst, *type, loans_of(iterables[i])); }
            const auto p{place_of(iterables[i])};
            const auto item{p ? element_of(*p) : stdx::none};
            if (item) { touch(inst, *item, type && !type->is_constant()); }
        }
        // Held by the loop, or paths that meet inside it would forget that it ended on one of them
        state_.held.insert_or_assign(inst, walked_loans);
        const flow_state in{std::move(state_)};
        flow_state       head{in};
        targets_.emplace_back<jump_target>({inst, open_.size()});
        captured_from_.emplace_back<capture_source>(
            {.from = {iterables.begin(), iterables.end()}, .iterates = true, .items = items});
        loan_set waited;
        // Running what it walks on may end what it held, which each turn does anew
        flow_state begun;
        while (true) {
            const auto lost{lost_verdicts_.size()};
            if (head) { head->waited.clear(); }
            begun = head;
            if (begun) {
                state_ = std::move(*begun);
                note_started(inst, tag::for_iter);
                begun = std::move(state_);
            }
            if (begun && (!later_.empty() || !deferred_.empty())) {
                state_ = std::move(*begun);
                // Each turn runs a generator on, and nothing else that it walks
                for (const auto& walks : resumed) {
                    const auto own{all_of(walks)};
                    // What it is suspended with is its own as well
                    auto kept{own};
                    add_loans(kept, all_of(walked_loans));
                    for (const auto id : own) {
                        if (later_.contains(id)) { invalidate_lent(inst, id, kept); }
                    }
                }
                auto own{run_on};
                add_loans(own, all_of(walked_loans));
                run_together(inst, frames, own);
                begun = std::move(state_);
            }
            auto last{walk(body, begun).state};
            last = merge(std::move(last), take(repeats_, inst).state);
            // The next turn reads what it walks over again
            if (last) {
                state_ = std::move(*last);
                use(inst, walked_loans);
                last = std::move(state_);
            }
            settle(last, walked_loans);
            waited = last ? last->waited : loan_set{};
            auto next{merge(head, last)};
            if (next == head && lost == lost_verdicts_.size()) { break; }
            head = std::move(next);
        }
        head = std::move(begun);
        if (head) {
            state_ = std::move(*head);
            end_lending(shared_by(waited, drained));
            head = std::move(state_);
        }
        captured_from_.pop_back();
        targets_.pop_back();
        const bool goes_on{arrive(inst, {walk(else_body, head), take(breaks_, inst)})};
        state_.held.erase(inst);
        return goes_on;
    }

    [[nodiscard]] auto match(inst_id inst) -> bool {
        auto             rec{a_.record(inst)};
        std::vector<ref> subjects;
        if (const auto only{rec.ref_field()}) { subjects.emplace_back(*only); }
        rec.skip_u32();
        const auto                    listed{rec.count()};
        std::vector<std::string_view> names;
        for (u32 i{0}; i < listed; ++i) {
            subjects.emplace_back(*rec.ref_field());
            names.emplace_back(entry_name(rec.str_field(), i));
        }
        rec.skip_index();
        for (const auto subject : subjects) {
            if (const auto p{place_of(subject)}) {
                use_way(inst, *p);
                touch(inst, *p, false);
            }
        }

        const auto before{state_};
        captured_from_.emplace_back<capture_source>(
            {.from = std::move(subjects), .names = std::move(names)});
        std::vector<walked> arms;
        const auto          count{rec.count()};
        std::array<bool, 2> covered{};
        for (u32 i{0}; i < count; ++i) {
            const auto patterns{rec.refs_field()};
            const auto pattern{rec.body_field()};
            const auto guard{rec.body_field()};
            const auto body{rec.body_field()};
            state_                         = before;
            captured_from_.back().patterns = patterns;
            const auto says{captured_from_.back().from.size() == 1
                                ? said_by_arm(patterns, !guard.empty(), covered)
                                : stdx::none};
            if (says) { assume(captured_from_.back().from.front(), *says); }
            if (names_failure(pattern) && captured_from_.back().from.size() == 1) {
                drop_failed(captured_from_.back().from.front());
            }
            for (const auto made : pattern) {
                if (mod_.tag_of(made) == tag::bind && a_.values_.contains(made)) { bind(made); }
            }
            flow_state taken{state_};
            if (!guard.empty()) { taken = walk(guard, std::move(taken)).state; }
            auto arm{walk(body, std::move(taken))};
            // What an arm captured ends with it
            if (arm.state) {
                state_ = std::move(*arm.state);
                end_scope(pattern);
                arm.state = std::move(state_);
            }
            arms.emplace_back(std::move(arm));
        }
        captured_from_.pop_back();
        return arrive(inst, std::move(arms));
    }

    // Reports a borrow that leaves by the result, or in what `keeper` refers to
    auto report_undeclared(u32                      id,
                           inst_id                  at,
                           stdx::option<inst_id>    keeper,
                           const comp::region_term& wanted) -> void {
        if (!reported_.insert(id).second) { return; }
        const auto& lent{loans_[id]};
        const auto  name{name_at(lent.of.root)};
        const auto  to{keeper ? name_at(*keeper) : std::string{}};
        const bool  computed{!keeper && wanted.what == comp::region_term::kind::LOST};
        auto        message{
            computed
                ? fmt::format("This returns what `{}` borrows, which the result's computed type "
                              "doesn't say; write the type out, with a region it shares with `{}`",
                              name,
                              name)
            : !keeper
                ? fmt::format("This returns what `{}` borrows, and the signature doesn't say so; "
                              "give both one region, as in `&'a T`",
                              name)
            : lent.region
                ? fmt::format("This keeps what `{}` borrows in `{}`, and the signature "
                              "doesn't say so; give both one region, as in `&'a T`",
                              name,
                              to)
                : fmt::format("This keeps a borrow of `{}` in `{}`, which outlives it", name, to)};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(lent.made), fmt::format("`{}` is borrowed here", name)));
        std::vector<diagnostic_fix> fixes;
        if (lent.region) {
            if (auto fix{declaring_fix(sig_->regions[*lent.region], wanted)}) {
                fixes.emplace_back(std::move(*fix));
            }
        }
        a_.comp_.report_borrow(a_.u_,
                               mod_.src_of(at),
                               lent.region ? sema::error::UNDECLARED_OUTLIVES
                                           : sema::error::BORROW_OUTLIVED,
                               std::move(message),
                               std::move(notes),
                               std::move(fixes));
    }

    // The name a local, a parameter or a capture is written with
    [[nodiscard]] auto name_at(inst_id root) const -> std::string {
        if (is_local(mod_.tag_of(root))) { return std::string{a_.record(root).str_field()}; }
        if (mod_.tag_of(root) == tag::capture && a_.fn_ && a_.fn_->env) {
            const auto& env{*a_.fn_->env};
            const auto  slot{mod_.data_of(root).un.aux};
            const auto  closure{env.type->get_data().as_opt<types::closure_t>()};
            const auto  at{slot < env.fields.size() ? env.fields[slot] : stdx::option<u32>{}};
            if (closure && at && *at < closure->captures.size()) {
                return std::string{closure->captures[*at].name};
            }
        }
        // A member's mention starts at its `.`
        const auto at{a_.comp_.span_of(a_.u_, mod_.src_of(root))};
        const auto written{a_.u_.source->source_between(at.start, at.end)};
        return std::string{written.starts_with('.') ? written.substr(1) : written};
    }

    // The name `term` is written with, without its `'`
    [[nodiscard]] static auto name_of(const comp::region_term& term) -> std::string_view {
        using kind = comp::region_term::kind;
        if (term.what == kind::STATIC) { return "static"; }
        if (term.what != kind::DECLARED) { return {}; }
        return term.owner->uir->region_scope_at(term.scope).declared[term.index].name;
    }

    // The fix making the signature say that `from` lives as long as `wanted`
    [[nodiscard]] auto declaring_fix(const comp::region_term& from, const comp::region_term& wanted)
        -> stdx::option<diagnostic_fix> {
        const auto& src{mod_.src_of(a_.fn_->func)};
        const auto  node{src.as_opt<ast::node_id>()};
        const auto  written{node ? a_.u_.source->ast.get_as_opt<ast::function_expr>(*node)
                                 : stdx::none};
        if (!written) { return stdx::none; }
        const auto longer{name_of(from)};
        const auto shorter{name_of(wanted)};
        if (!longer.empty() && !shorter.empty()) {
            const auto own{std::ranges::find_if(written->region_params, [&](const auto& param) {
                return param.region.name == longer;
            })};
            if (own == written->region_params.end() || shorter == "static") { return stdx::none; }
            return sema::outlives_fix(*own, shorter);
        }

        const bool fresh{longer.empty() && shorter.empty()};
        const auto name{fresh ? comp::region_slots::fresh_region(a_.u_, a_.fn_->func, "a")
                              : std::string{longer.empty() ? shorter : longer}};
        std::vector<sema::region_site> sites;
        for (const auto* term : {&from, &wanted}) {
            if (!name_of(*term).empty()) { continue; }
            const auto site{comp::region_slots::site_of(a_.u_, *term)};
            if (!site) { return stdx::none; }
            sites.emplace_back(*site);
        }
        const sema::region_list list{.declared = written->region_params,
                                     .start    = a_.u_.source->ast.location_of(*node),
                                     .keyword  = "fn"};
        return sema::name_region_fix(
            *a_.u_.source, sites, name, fresh ? stdx::option<sema::region_list>{list} : stdx::none);
    }

    // The fix that copies what the closure `made` captures by reference into it
    [[nodiscard]] auto copy_fixes(inst_id made) const -> std::vector<diagnostic_fix> {
        const auto node{mod_.tag_of(made) == tag::closure ? mod_.src_of(made).as_opt<ast::node_id>()
                                                          : stdx::none};
        const auto type{type_of(inst_ref(made))};
        const auto closure{type ? closure_in(*type) : stdx::none};
        const auto& tree{a_.u_.source->ast};
        const auto  fn{node ? tree.get_as_opt<ast::function_expr>(*node) : stdx::none};
        if (!closure || !fn || !fn->body) { return {}; }

        // Copying only some would leave the closure borrowing
        std::vector<fix_edit> edits;
        std::string           names;
        std::string           unlisted;
        bool                  moved{false};
        bool                  copied{false};
        for (const auto& capture : closure->captures) {
            const bool written{capture.mode == types::capture_mode::MUT_REF};
            if (!written && capture.mode != types::capture_mode::REF) { continue; }
            // A capturing generic is borrowed mutably only to be called, which a plain copy can be
            const bool keeps_writes{written && !capture.captured_type->is_generic_value()};
            const bool moves{
                types::is_move_only(a_.comp_.ctx().move_only_types, *capture.captured_type)};
            moved  = moved || moves;
            copied = copied || !moves;
            const auto copy{fmt::format(
                "{}{}{}", moves ? "move " : "", keeps_writes ? "mut " : "", capture.name)};
            names += fmt::format("{}'{}'", names.empty() ? "" : ", ", capture.name);
            const auto listed{std::ranges::find_if(fn->captures, [&](const auto& entry) {
                return tree.get_as<ast::identifier_expr>(entry.name).name == capture.name;
            })};
            if (listed == fn->captures.end()) {
                unlisted += fmt::format("{}{}", unlisted.empty() ? "" : ", ", copy);
            } else {
                edits.emplace_back(copy_capture_edit(tree, *listed, copy));
            }
        }
        if (names.empty()) { return {}; }
        if (!unlisted.empty()) { edits.emplace_back(add_capture_edit(tree, *fn, unlisted)); }
        return {{.title = fmt::format("{} {} into the closure",
                                      !moved    ? "Copy"
                                      : !copied ? "Move"
                                                : "Copy or move",
                                      names),
                 .edits = std::move(edits)}};
    }

    auto report(u32 id, inst_id at, stdx::option<ending> how) -> void {
        if (!reported_.insert(id).second) { return; }
        const auto& lent{loans_[id]};
        if (lent.contents) { return report_contents(lent, at, *how); }
        const bool                   temporary{!is_named(lent.of.root)};
        const auto                   name{temporary ? std::string{"the temporary"}
                                                    : fmt::format("`{}`", name_at(lent.of.root))};
        auto                         message{[&] {
            const bool closure{mod_.tag_of(lent.made) == tag::closure};
            if (!how && closure && lent.of.root == lent.made) {
                return std::string{
                    "This returns a `dyn Fn` of a closure, which borrows what the closure captured "
                    "and ends with the function; return the closure by its own type, as an `auto` "
                    "result does"};
            }
            if (!how && closure) {
                return fmt::format(
                    "This returns a borrow of {0}, which ends with the function; "
                    "list {0} in the closure's capture clause to {1} it",
                    name,
                    lent.type && types::is_move_only(a_.comp_.ctx().move_only_types, *lent.type)
                        ? "move"
                        : "copy");
            }
            if (!how) {
                return fmt::format("This returns a borrow of {}, which ends with the function; "
                                   "return the value itself, or borrow from an argument",
                                   name);
            }
            switch (how->why) {
            case ending_kind::SCOPE:
                return fmt::format("This uses a borrow of {} after the block that declares it, so "
                                   "it reads what is gone; declare {} further out",
                                   name,
                                   name);
            case ending_kind::MOVED:
                return fmt::format("This uses a borrow of {} after {} was moved", name, name);
            case ending_kind::DROPPED:
                if (ends_with_call_.contains(lent.of.root) && how->at == lent.of.root) {
                    return std::string{
                        "This uses a borrow of what a default argument of this call made, which "
                        "went away as the call returned; write the argument, bound with `let` "
                        "first"};
                }
                if (temporary) {
                    return std::string{
                        "This uses a borrow of a value nothing names, which was dropped as the "
                        "statement or the condition that made it ended; bind it with `let` first"};
                }
                return fmt::format("This uses a borrow of {} after {} was dropped, as its scope "
                                   "ends; hand on {} itself, or declare it further out",
                                   name,
                                   name,
                                   name);
            case ending_kind::REPLACED:
                return fmt::format("This uses a borrow of what {} held, after it was given another "
                                   "value",
                                   name);
            case ending_kind::REMADE:
                return std::string{"This uses a borrow of a value nothing names, which a later "
                                   "turn of the loop makes again in the same place; bind it with "
                                   "`let` first, or keep the value itself"};
            case ending_kind::FREED:
                if (how->unless) {
                    return fmt::format("This uses {} after a call that may have freed it; it is "
                                       "still there only where that call failed, so look at its "
                                       "result first",
                                       name);
                }
                return fmt::format("This uses {} after it was freed", name);
            case ending_kind::INVALIDATED:
            case ending_kind::OVERWRITTEN: break;
            }
            return std::string{};
        }()};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(lent.made), fmt::format("{} is borrowed here", name)));
        if (how && how->why != ending_kind::SCOPE && how->why != ending_kind::DROPPED &&
            how->why != ending_kind::REMADE) {
            notes.emplace_back(a_.comp_.located_note(
                a_.u_,
                mod_.src_of(how->at),
                fmt::format("{} is {} here",
                            name,
                            how->why == ending_kind::MOVED   ? "moved"
                            : how->why == ending_kind::FREED ? "freed"
                                                             : "given another value")));
        } else {
            notes.emplace_back(a_.comp_.located_note(
                a_.u_,
                mod_.src_of(lent.of.root),
                fmt::format("{} is {} here", name, temporary ? "made" : "declared")));
        }
        a_.comp_.report_borrow(a_.u_,
                               mod_.src_of(at),
                               sema::error::BORROW_OUTLIVED,
                               by_drop(std::move(message)),
                               std::move(notes),
                               temporary && how && how->why == ending_kind::DROPPED
                                   ? let_fixes(lent.of.root, how->at)
                                   : copy_fixes(lent.made));
    }

    auto report_lent(u32 id, inst_id at, const lending& how) -> void {
        if (!reported_lent_.insert(id).second) { return; }
        const auto& lent{loans_[id]};
        const bool  named{is_named(lent.of.root)};
        const auto  name{named ? fmt::format("`{}`", name_at(lent.of.root)) : "this"};
        const bool  again{how.at == at};
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(at),
            sema::error::LENT_TO_THREAD,
            again ? fmt::format("{} is lent to another thread at each turn of this loop, and the "
                                "one before may still be using it; give each a part of its own, "
                                "as `std.mem.chunks` does, or join it first",
                                name)
                  : fmt::format("{} is lent to another thread, which may {} it at the same time; "
                                "join that thread first, or share a `std.Atomic` or a "
                                "`std.sync.Mutex`",
                                name,
                                how.may_write ? "write" : "read"),
            {a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is borrowed here"),
             a_.comp_.located_note(a_.u_, mod_.src_of(how.at), "and lent to the thread here")});
    }

    // `message` about a use, which is the drop of a local while one is being dropped
    [[nodiscard]] auto by_drop(std::string message) const -> std::string {
        constexpr std::string_view USES{"This uses"};
        if (!dropping_ || !is_named(*dropping_) || !message.starts_with(USES)) { return message; }
        return fmt::format("Dropping `{}` uses{}",
                           name_at(*dropping_),
                           std::string_view{message}.substr(USES.size()));
    }

    auto report_contents(const loan& lent, inst_id at, const ending& how) -> void {
        const auto noted{[&](std::vector<diagnostic_note> notes) {
            const auto told{told_.find(how.at)};
            if (told != told_.end()) { notes.emplace_back(told->second); }
            return notes;
        }};
        if (how.why == ending_kind::FREED) {
            return a_.comp_.report_borrow(
                a_.u_,
                mod_.src_of(at),
                sema::error::BORROW_OUTLIVED,
                by_drop("This uses memory after it was freed"),
                noted({a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is allocated here"),
                       a_.comp_.located_note(a_.u_, mod_.src_of(how.at), "and freed here")}));
        }
        const auto  named{std::ranges::find_if(
            lent.places, [&](const place_base& place) { return is_named(place.root); })};
        std::string name;
        if (named != lent.places.end()) {
            name = name_at(named->root);
            // The field that owns the memory says less than what it is a field of
            const auto steps{
                gsl::span{named->path}.first(named->path.size() - (lent.exact ? 1 : 0))};
            for (const auto step : steps) {
                if (step != THROUGH && !is_element(step) && !is_part(step) &&
                    !is_behind_slot(step)) {
                    name += fmt::format(".{}", step);
                }
            }
        }
        const auto shown{name.empty() ? std::string{"the value"} : fmt::format("`{}`", name)};
        const bool replaced{how.why == ending_kind::OVERWRITTEN};
        a_.comp_.report_borrow(
            a_.u_,
            mod_.src_of(at),
            sema::error::BORROW_OUTLIVED,
            by_drop(replaced
                        ? fmt::format("This uses a borrow of what {} held, after it was given "
                                      "another value, which dropped that",
                                      shown)
                        : fmt::format("This uses a borrow of what {} holds, after a call that may "
                                      "have moved or released it; borrow it again after the call",
                                      shown)),
            noted({a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is borrowed here"),
                   a_.comp_.located_note(
                       a_.u_,
                       mod_.src_of(how.at),
                       replaced ? fmt::format("{} is given another value here", shown)
                                : fmt::format("What {} holds may move here", shown))}));
    }

    // The fix that names the temporary `made` before what ends it at `ended`
    [[nodiscard]] auto let_fixes(inst_id made, inst_id ended) const -> std::vector<diagnostic_fix> {
        const auto& m{*a_.u_.source};
        const auto  value{a_.comp_.span_of(a_.u_, mod_.src_of(made))};
        const auto  whole{a_.comp_.span_of(a_.u_, mod_.src_of(ended))};
        const auto  before{m.source_between({whole.start.line, 0}, whole.start)};
        const auto  indent{before.substr(0, before.find_first_not_of(" \t"))};
        // Only what starts a line has a place for a statement in front of it, as an `if` does
        const auto lead{before.substr(indent.size())};
        if (!lead.empty() && lead != "if (") { return {}; }
        const source_location start{whole.start.line, whole.start.column - lead.size()};
        return {{.title = "Bind it with `let` first",
                 .edits = {{.span        = {start, start},
                            .replacement = fmt::format("let held = {};\n{}",
                                                       m.source_between(value.start, value.end),
                                                       indent)},
                           {.span = value, .replacement = "held"}}}};
    }

    // Marks loans `at` made as ones nothing is written through
    auto read_only(inst_id at, const loan_set& loans) -> void {
        for (const auto id : loans) {
            if (loans_[id].made == at) { loans_[id].writable = false; }
        }
    }

  private:
    // The same for memory that a parameter's value owns, by the field it was read from
    struct owned_twin {
        u32        of;
        bool       stale;
        place_path field;
        u32        twin;
    };

  private:
    // Parts of a loan's key: of memory the value owns, and of what a value holds
    static constexpr u32 OWN_PARTS{1U << 31U};
    static constexpr u32 CONTENTS{1U << 30U};
    // What a frame holds, and what a call stored and then changed, apart from what others are given
    static constexpr u32 FRAME_PART{1U << 14U};
    static constexpr u32 STALE_PART{1U << 13U};
    static constexpr u32 ERASED_CLOSURE{1U << 29U};
    static constexpr u32 STATIC_RESULT{1U << 28U};
    static constexpr u32 TEMPORARY{1U << 27U};
    static constexpr u32 OF_CAPTURES{1U << 26U};
    // Stands for what a closure captured where an argument's place goes
    static constexpr usize CAPTURED{0xFFFFUZ};

  private:
    analyzer&          a_;
    const module_t&    mod_;
    comp::region_slots regions_;
    path_state         state_;
    std::vector<loan>  loans_;
    // The signature it is checked against once more, to see that it keeps its type arguments apart
    stdx::option<const comp::signature_regions&> apart_;
    // The function's own signature, and which of its parameters each `param` is
    stdx::option<const comp::signature_regions&> sig_;
    ankerl::unordered_dense::map<inst_id, usize> params_;
    // Each loan by the instruction that lends, and which of its parts
    ankerl::unordered_dense::map<u64, u32> loan_ids_;
    // What each call of this body by itself gives its parameters, of what they are themselves
    // The calls that made a frame, and those of them that ran in the call being checked
    std::vector<deferred_call> deferred_;
    std::vector<usize>         ran_;
    // The loans that each stand for a frame
    ankerl::unordered_dense::set<u32>                                     frames_;
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, bool> frame_types_;
    // The outcomes that each `.await` made known
    ankerl::unordered_dense::map<inst_id, std::array<stdx::option<u32>, 2>> awaited_;
    // What is left in a field where the call that would have refilled it failed
    ankerl::unordered_dense::map<u32, u32> left_;
    ankerl::unordered_dense::set<u32>      left_in_;
    // What a parameter was given holding, as a value read from it before it was refilled
    ankerl::unordered_dense::map<u32, u32> old_twins_;
    ankerl::unordered_dense::set<u32>      old_;
    ankerl::unordered_dense::map<u32, u32> first_twins_;
    std::vector<owned_twin>                owned_twins_;
    ankerl::unordered_dense::set<u32>      first_;
    // Tells apart what lies behind each borrow that one call leads on to
    ankerl::unordered_dense::map<u32, u32> behind_parts_;
    // The value returned that is known to be a failure here
    stdx::option<inst_id> failing_;
    // The value that a `?` found to be a failure, and what it borrows
    stdx::option<ref> propagating_;
    slot_loans        propagated_;
    // The last instruction that uses each value in the body that makes it, where more runs between
    ankerl::unordered_dense::map<inst_id, inst_id>              last_uses_;
    ankerl::unordered_dense::map<inst_id, std::vector<inst_id>> ends_waiting_;
    // The values that wait for their use on the way here, and in how many bodies each was made
    std::vector<std::pair<inst_id, usize>> waiting_;
    // Those whose last use lies in a body that the instruction using them holds
    ankerl::unordered_dense::set<inst_id> used_inside_;
    // Those of them that are places, whose address is what is used
    ankerl::unordered_dense::set<inst_id> ways_;
    // The receivers that were copied before the arguments of their calls ran
    ankerl::unordered_dense::map<inst_id, argument> copied_;
    // The local being dropped, whose drop is what uses a borrow then
    stdx::option<inst_id> dropping_;
    // What a `ret` gives that was read before the drops on the way there
    slot_loans read_result_;
    // The memory each call took from each allocator it was given
    ankerl::unordered_dense::map<u64, u32> allocations_;
    // What each instruction's own value carries, on the path being walked
    ankerl::unordered_dense::map<inst_id, slot_loans> made_;
    // The parts of each value whose type comes from where it goes
    ankerl::unordered_dense::map<inst_id, shape> shapes_;
    std::vector<gsl::span<const inst_id>>        open_;
    std::vector<jump_target>                     targets_;
    std::vector<capture_source>                  captured_from_;
    pending                                      breaks_;
    pending                                      repeats_;
    stdx::option<inst_id>                        next_;
    // The instruction being walked
    inst_id                           now_{};
    ankerl::unordered_dense::set<u32> reported_;
    // Parameters already said to lack an `@[invalidates]`
    ankerl::unordered_dense::set<inst_id> unmarked_;
    // What this body, of a function written in another, does with its parameters' borrows
    body_borrows own_borrows_;
    // Where the function that a call is of did what ended a borrow
    ankerl::unordered_dense::map<inst_id, diagnostic_note> told_;
    // What stands for a loan of an earlier turn, once the loan is made again
    ankerl::unordered_dense::map<u32, u32> older_;
    // What stands for a loan where one path ended it and what holds it came from another
    ankerl::unordered_dense::map<u32, u32> twins_;
    ankerl::unordered_dense::map<u32, u32> twin_of_;
    // What stands for a loan in the local that was freed, where it was one of several
    ankerl::unordered_dense::map<u32, u32> buried_;
    ankerl::unordered_dense::set<u32>      buried_in_;
    // What a call stored in place of the memory it freed
    ankerl::unordered_dense::map<u32, u32> replacements_;
    // What each `~` step goes from, and to something in it that a call picked
    std::vector<std::pair<gsl::not_null<const types::type*>, gsl::not_null<const types::type*>>>
        picked_;
    // Whether what is walked runs at compile time, where nothing is made in a frame
    bool at_comptime_{false};
    // What the call being walked lent to threads, which it doesn't meet itself
    loan_set lent_now_;
    // Whether any value's memory was given something that its other handles see
    bool shares_{false};
    // The calls that gave a borrow of something that lasts as long as the program
    ankerl::unordered_dense::set<inst_id> statics_;
    // The first mention of each mutable global, by its symbol
    ankerl::unordered_dense::map<std::string_view, inst_id> globals_;
    // The first mention of each capture, by its slot
    ankerl::unordered_dense::map<u32, inst_id> captures_;
    // The parts `@[disjoint]` calls gave, by the call and its slot, then what each is part of
    ankerl::unordered_dense::map<std::pair<u64, u64>, u32> part_ids_;
    // Loans already said to be in use by another thread
    ankerl::unordered_dense::set<u32> reported_lent_;
    // Loans of what a future's body may move until it is awaited, and of what it may free
    ankerl::unordered_dense::set<u32> later_;
    // With the outcome without which it won't
    ankerl::unordered_dense::map<u32, stdx::option<u32>> freed_later_;
    // What each value that isn't a local says of the outcomes
    ankerl::unordered_dense::map<inst_id, verdict> verdicts_;
    // The locals that something else may write to, which say nothing
    ankerl::unordered_dense::set<inst_id> lost_verdicts_;
    // What a call lent a copy of, which has no address of its own
    ankerl::unordered_dense::set<inst_id> copies_;
    // Calls whose defaults lent what they made, which goes away with the call
    ankerl::unordered_dense::set<inst_id> ends_with_call_;
    // Where the body starts generators and futures, and the moves after that already reported
    stdx::option<started_frames>          starts_;
    ankerl::unordered_dense::set<inst_id> reported_moves_;
    // The outcome of the call being walked, once it has one
    std::array<stdx::option<u32>, 2> outcomes_{};
    // The loan of what each call freed that a parameter only holds
    ankerl::unordered_dense::map<inst_id, u32> released_;
    // What stands for the memory where the loan is of its allocator too
    ankerl::unordered_dense::map<u32, u32> release_marks_;
    // Whether what is walked runs where the frame is dropped instead of resumed
    bool cancelling_{false};
    // Whether a `return` was walked
    bool gave_{false};
};

auto analyzer::split_regions(gsl::span<const inst_id> body) -> void {
    const auto apart{comp::region_slots{comp_}.apart_signature(*fn_)};
    const auto known{comp_.borrows_of(*fn_)};
    if (!apart || !known) { return; }
    auto       merged{*known};
    const auto warnings{comp_.warning_count()};
    const auto before{comp_.speculate()};
    const auto reported{comp_.report_count()};
    borrow_check{*this, apart}.run(body);
    if (comp_.report_count() == reported) {
        auto told{*comp_.borrows_of(*fn_)};
        told.crossings = std::move(merged.crossings);
        merged         = std::move(told);
    }
    comp_.set_borrows(*fn_, std::move(merged));
    comp_.abandon(before);
    comp_.drop_warnings(warnings);
}

auto analyzer::check_borrows(gsl::span<const inst_id> body, bool is_probe) -> void {
    PROFILE_FUNCTION();
    // A call that leaves defaults off is checked against the function itself
    if (fn_ && is_default_helper(*fn_)) { return; }
    const auto reported{comp_.report_count()};
    borrow_check{*this}.run(body);
    if (fn_ && !is_probe && comp_.report_count() == reported) { split_regions(body); }
    if (!is_probe) { comp::races::note_body(*this); }
}

} // namespace ghoti::sema::analysis
