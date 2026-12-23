#include "gir/place.hh"

#include <algorithm>
#include <iterator>
#include <limits>
#include <ranges>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "gir/segment.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/type.hh"

namespace ghoti::gir {

namespace {

// Where an instruction is: its segment's index and its place in the segment's order
struct position {
    usize seg;
    u64   at;

    [[nodiscard]] auto operator==(const position&) const -> bool = default;
};

// How far apart a segment's instructions are numbered, leaving room to insert between them
constexpr u64 POSITION_GAP{u64{1} << 32U};

// Part of a slot: the constant indices from its base, anything under them included
struct region {
    local_id           base;
    std::vector<value> steps;

    // Whether the two share a byte: neither's steps leave the other's at a different index
    [[nodiscard]] auto overlaps(const region& other) const -> bool {
        if (base != other.base) { return false; }
        const auto n{std::min(steps.size(), other.steps.size())};
        for (usize i{0}; i < n; ++i) {
            if (steps[i].data != other.steps[i].data) { return false; }
        }
        return true;
    }
};

// A read, write or escape of part of a slot, by the instruction at `where` through `through`
struct access {
    position where;
    local_id through;
    bool     escapes{false};
};

// Whether a result of `type` is held in memory as a whole, so placing it saves a copy
[[nodiscard]] auto is_placeable(const types::type& type) -> bool {
    if (type.is_volatile()) { return false; }
    switch (type.get_kind()) {
    case types::type_kind::STRUCT:
    case types::type_kind::UNION:
    case types::type_kind::ARRAY:
    case types::type_kind::FRAME:
    case types::type_kind::CLOSURE: return true;
    default:                        return false;
    }
}

// The local a store writes
[[nodiscard]] auto stored_to(const instruction& store) -> stdx::option<local_id> {
    if (store.result) { return store.result; }
    if (store.operands.size() >= 2 && store.operands[1].is_local()) {
        return store.operands[1].local();
    }
    return stdx::none;
}

[[nodiscard]] auto derives(const instruction& inst) -> bool {
    return inst.kind == instruction_kind::GET_ELEMENT_PTR ||
           inst.kind == instruction_kind::PTR_CAST;
}

// How `inst` uses the local it reads as operand `index`
enum class use_kind : u8 {
    ADDRESS, // computes an address into what it points at
    ACCESS,  // reads or writes what it points at, and nothing more
    ESCAPE,  // hands the address on, after which anything may reach it
};

[[nodiscard]] auto use_of(const instruction& inst, usize index) -> use_kind {
    switch (inst.kind) {
    case instruction_kind::LOAD:            return index == 0 ? use_kind::ACCESS : use_kind::ESCAPE;
    case instruction_kind::STORE:           return index == 1 ? use_kind::ACCESS : use_kind::ESCAPE;
    case instruction_kind::GET_ELEMENT_PTR:
    case instruction_kind::PTR_CAST: return index == 0 ? use_kind::ADDRESS : use_kind::ESCAPE;
    default:                         return use_kind::ESCAPE;
    }
}

// Each local `inst` reads, with how it uses it
template <typename Visit> auto for_each_use(const instruction& inst, Visit&& visit) -> void {
    for (usize i{0}; i < inst.operands.size(); ++i) {
        if (inst.operands[i].is_local()) { visit(inst.operands[i].local(), use_of(inst, i)); }
    }
    if (inst.kind == instruction_kind::STORE && inst.result) {
        visit(*inst.result, use_kind::ACCESS);
    }
    if (inst.destination && inst.destination->is_local()) {
        visit(inst.destination->local(), use_kind::ACCESS);
    }
    if (inst.asm_info) {
        for (const auto& output : inst.asm_info->output_addrs) {
            if (output.is_local()) { visit(output.local(), use_kind::ESCAPE); }
        }
    }
}

// Rewrites one function's copies into placed results, one at a time until none is left
class placer {
  public:
    placer(function& fn, placement_options options) : fn_{fn}, options_{options} {}

    auto run() -> void {
        if (!has_candidate()) { return; }
        dominators();
        index();
        // A rewrite may free up a copy before it, so passes run until one rewrites nothing
        while (rewrite_all()) {}
        if (options_.result_slot) { place_returned_slot(); }
        drop_self_copies();
    }

  private:
    [[nodiscard]] auto segments() -> std::vector<gsl::not_null<segment*>>& {
        return fn_.get_segments();
    }
    [[nodiscard]] auto at(position p) const -> instruction& {
        return *fn_.get_segments()[p.seg]->get_instructions()[offset_of(p)];
    }

    // Where in its segment's list the instruction at `p`, or else the first one after it, is
    [[nodiscard]] auto offset_of(position p) const -> usize {
        const auto& keys{keys_[p.seg]};
        return static_cast<usize>(std::ranges::lower_bound(keys, p.at) - keys.begin());
    }

    [[nodiscard]] static auto is_candidate(const instruction& inst) -> bool {
        return inst.result && inst.type && is_placeable(*inst.type) &&
               (inst.kind == instruction_kind::LOAD ||
                (inst.kind == instruction_kind::CALL && !inst.call_modifier));
    }

    [[nodiscard]] auto has_candidate() -> bool {
        return std::ranges::any_of(segments(), [](const auto seg) {
            return std::ranges::any_of(seg->get_instructions(),
                                       [](const auto inst) { return is_candidate(*inst); });
        });
    }

    // The alloca or result slot an address points into, through element pointers and casts
    [[nodiscard]] auto base_of(local_id id) const -> stdx::option<local_id> {
        if (id.is_alloca() || id.is_result()) { return id; }
        if (const auto found{derived_.find(id)}; found != derived_.end()) { return found->second; }
        return stdx::none;
    }

    // The part of its slot an address reaches: a runtime index or a cast reaches all under it
    [[nodiscard]] auto region_of(local_id id) const -> region {
        std::vector<value> steps;
        auto               from{id};
        bool               cut{false};
        while (!from.is_alloca() && !from.is_result()) {
            const auto& inst{*def_inst_.at(from)};
            if (inst.kind == instruction_kind::PTR_CAST) {
                steps.clear();
                cut = true;
            } else if (!cut) {
                std::vector<value> here;
                for (const auto& index : inst.operands | std::views::drop(1)) {
                    if (!index.is_constant()) {
                        here.clear();
                        steps.clear();
                        break;
                    }
                    here.emplace_back(index);
                }
                steps.insert(steps.begin(), here.begin(), here.end());
            }
            from = inst.operands[0].local();
        }
        return region{.base = from, .steps = std::move(steps)};
    }

    // Numbers every instruction and records what each defines and uses
    auto index() -> void {
        defs_.clear();
        def_inst_.clear();
        derived_.clear();
        accesses_.clear();
        users_.clear();
        auto& segs{segments()};
        keys_.assign(segs.size(), {});
        for (usize s{0}; s < segs.size(); ++s) {
            const auto& insts{segs[s]->get_instructions()};
            keys_[s].reserve(insts.size());
            for (usize i{0}; i < insts.size(); ++i) {
                keys_[s].emplace_back((i + 1) * POSITION_GAP);
                note_definition(*insts[i], position{s, keys_[s].back()});
            }
        }

        // An element pointer or cast of an address points into the same slot
        for (bool changed{true}; changed;) {
            changed = false;
            for (const auto seg : segs) {
                for (const auto inst : seg->get_instructions()) {
                    if (!derives(*inst) || !inst->result || inst->operands.empty() ||
                        !inst->operands[0].is_local() || derived_.contains(*inst->result)) {
                        continue;
                    }
                    if (const auto base{base_of(inst->operands[0].local())}) {
                        derived_.emplace(*inst->result, *base);
                        changed = true;
                    }
                }
            }
        }

        for (usize s{0}; s < segs.size(); ++s) {
            const auto& insts{segs[s]->get_instructions()};
            for (usize i{0}; i < insts.size(); ++i) {
                note_uses(*insts[i], position{s, keys_[s][i]});
            }
        }
    }

    auto note_definition(const instruction& inst, position p) -> void {
        if (!inst.result || inst.kind == instruction_kind::STORE) { return; }
        defs_.insert_or_assign(*inst.result, p);
        def_inst_.insert_or_assign(*inst.result, &inst);
    }

    auto note_uses(const instruction& inst, position p) -> void {
        for_each_use(inst, [&](local_id id, use_kind how) {
            users_[id].emplace_back(p);
            const auto base{base_of(id)};
            if (!base || how == use_kind::ADDRESS) { return; }
            accesses_[*base].emplace_back(
                access{.where = p, .through = id, .escapes = how == use_kind::ESCAPE});
        });
    }

    auto forget_uses(const instruction& inst, position p) -> void {
        for_each_use(inst, [&](local_id id, use_kind) {
            std::erase(users_[id], p);
            if (const auto base{base_of(id)}) {
                std::erase_if(accesses_[*base], [&](const access& a) { return a.where == p; });
            }
        });
    }

    // Whether anything but a load, a store or an address into it takes `slot`'s address
    [[nodiscard]] auto escapes(local_id slot) const -> bool {
        const auto found{accesses_.find(slot)};
        return found != accesses_.end() && std::ranges::any_of(found->second, &access::escapes);
    }

    // Each segment's immediate dominator, by the iterative algorithm over reverse postorder
    auto dominators() -> void {
        const auto& segs{segments()};
        const auto  n{segs.size()};
        succs_.assign(n, {});
        for (usize s{0}; s < n; ++s) {
            const auto term{segs[s]->get_terminator_opt()};
            if (!term) { continue; }
            for (const auto t : {term->target_segment, term->true_segment, term->false_segment}) {
                if (t && std::to_underlying(*t) < n) {
                    succs_[s].emplace_back(std::to_underlying(*t));
                }
            }
        }

        std::vector<usize>                   order;
        std::vector<bool>                    seen(n, false);
        std::vector<std::pair<usize, usize>> stack;
        if (n > 0) {
            stack.emplace_back(0, 0);
            seen[0] = true;
        }
        while (!stack.empty()) {
            auto& [s, next]{stack.back()};
            if (next < succs_[s].size()) {
                const auto t{succs_[s][next++]};
                if (!seen[t]) {
                    seen[t] = true;
                    stack.emplace_back(t, 0);
                }
                continue;
            }
            order.emplace_back(s);
            stack.pop_back();
        }
        std::ranges::reverse(order);
        rpo_.assign(n, n);
        for (usize i{0}; i < order.size(); ++i) { rpo_[order[i]] = i; }
        std::vector<std::vector<usize>> preds(n);
        for (usize s{0}; s < n; ++s) {
            for (const auto t : succs_[s]) { preds[t].emplace_back(s); }
        }

        idom_.assign(n, n);
        if (n > 0) { idom_[0] = 0; }
        for (bool changed{true}; changed;) {
            changed = false;
            for (const auto s : order) {
                if (s == 0) { continue; }
                usize dom{n};
                for (const auto p : preds[s]) {
                    if (idom_[p] == n) { continue; }
                    dom = dom == n ? p : intersect(p, dom);
                }
                if (dom != idom_[s]) {
                    idom_[s] = dom;
                    changed  = true;
                }
            }
        }
    }

    [[nodiscard]] auto intersect(usize a, usize b) const -> usize {
        while (a != b) {
            while (rpo_[a] > rpo_[b]) { a = idom_[a]; }
            while (rpo_[b] > rpo_[a]) { b = idom_[b]; }
        }
        return a;
    }

    // Whether every path from the entry to `b` passes `a` first
    [[nodiscard]] auto dominates(position a, position b) const -> bool {
        if (a.seg == b.seg) { return a.at <= b.at; }
        const auto n{idom_.size()};
        if (idom_[b.seg] == n) { return false; }
        for (auto s{b.seg}; s != 0; s = idom_[s]) {
            if (idom_[s] == a.seg) { return true; }
        }
        return a.seg == 0;
    }

    // Whether no other access of `place` runs before `store` or while what `from` makes is live
    [[nodiscard]] auto fresh_at(const region& place, position store, position from) const -> bool {
        const auto found{accesses_.find(place.base)};
        if (found == accesses_.end()) { return true; }
        return std::ranges::all_of(found->second, [&](const access& a) {
            if (a.where == store || !region_of(a.through).overlaps(place)) { return true; }
            if (dominates(store, a.where)) { return true; }
            return !reaches(a.where, store) && !reaches(from, a.where);
        });
    }

    // Whether `store` may write `place` in place: no escape reaches it and no access comes first
    [[nodiscard]] auto assignable(const region& place, position store, position from) const
        -> bool {
        const auto found{accesses_.find(place.base)};
        if (found == accesses_.end()) { return true; }
        return std::ranges::all_of(found->second, [&](const access& a) {
            if (a.escapes && (a.where == from || reaches(a.where, from))) { return false; }
            if (a.where == store || !region_of(a.through).overlaps(place)) { return true; }
            return dominates(store, a.where) || !reaches(from, a.where, store);
        });
    }

    // Whether control can run `to` after `from`, without passing `avoid` when given
    [[nodiscard]] auto
    reaches(position from, position to, stdx::option<position> avoid = stdx::none) const -> bool {
        // Leaving the segment would pass `avoid`, so only what lies before it is reached
        if (avoid && avoid->seg == from.seg && avoid->at > from.at) {
            return to.seg == from.seg && to.at > from.at && to.at < avoid->at;
        }
        if (from.seg == to.seg && to.at > from.at) { return true; }
        std::vector<bool>  visited(succs_.size(), false);
        std::vector<usize> work{succs_[from.seg]};
        while (!work.empty()) {
            const auto s{work.back()};
            work.pop_back();
            if (visited[s]) { continue; }
            visited[s] = true;
            // A segment the path enters at its start reaches `to` unless `avoid` comes first
            if (s == to.seg && (!avoid || avoid->seg != s || avoid->at >= to.at)) { return true; }
            if (avoid && avoid->seg == s) { continue; }
            for (const auto t : succs_[s]) { work.emplace_back(t); }
        }
        return false;
    }

    // The element pointers from an address's base to it, all at constant indices
    [[nodiscard]] auto constant_path(local_id address) const
        -> stdx::option<std::vector<gsl::not_null<const instruction*>>> {
        std::vector<gsl::not_null<const instruction*>> path;
        for (auto id{address}; !id.is_alloca() && !id.is_result();) {
            const auto found{def_inst_.find(id)};
            if (found == def_inst_.end()) { return stdx::none; }
            const auto& inst{*found->second};
            // A packed struct's field may sit below its type's alignment, which no result may
            const auto packed{[](const value& base) {
                const auto st{base.type ? base.type->get_data().as_opt<types::struct_t>()
                                        : stdx::none};
                return st && st->is_packed;
            }};
            const bool constant{
                inst.kind == instruction_kind::GET_ELEMENT_PTR && !inst.operands.empty() &&
                inst.operands[0].is_local() && !packed(inst.operands[0]) &&
                std::ranges::all_of(inst.operands | std::views::drop(1),
                                    [](const value& v) { return v.is_constant(); })};
            if (!constant) { return stdx::none; }
            path.emplace_back(&inst);
            id = inst.operands[0].local();
        }
        std::ranges::reverse(path);
        return path;
    }

    auto erase(position p) -> void {
        const auto  offset{static_cast<idiff>(offset_of(p))};
        const auto& inst{at(p)};
        forget_uses(inst, p);
        if (inst.result && inst.kind != instruction_kind::STORE) {
            defs_.erase(*inst.result);
            def_inst_.erase(*inst.result);
        }
        auto& insts{segments()[p.seg]->get_instructions()};
        insts.erase(insts.begin() + offset);
        keys_[p.seg].erase(keys_[p.seg].begin() + offset);
    }

    // The position before the instruction at `before`
    [[nodiscard]] auto prior(position before) const -> u64 {
        const auto offset{offset_of(before)};
        return offset == 0 ? 0 : keys_[before.seg][offset - 1];
    }

    // Puts `insts` just before the instruction at `before`, in order
    auto insert(position before, gsl::span<const gsl::not_null<instruction*>> insts) -> void {
        const auto from{prior(before)};
        const auto step{(before.at - from) / (insts.size() + 1)};
        ASSERT(step > 0, "room was made for what is inserted");
        auto&      list{segments()[before.seg]->get_instructions()};
        auto&      keys{keys_[before.seg]};
        const auto offset{static_cast<idiff>(offset_of(before))};
        list.insert(list.begin() + offset, insts.begin(), insts.end());
        std::vector<u64> made;
        for (usize i{0}; i < insts.size(); ++i) { made.emplace_back(from + (step * (i + 1))); }
        keys.insert(keys.begin() + offset, made.begin(), made.end());

        for (usize i{0}; i < insts.size(); ++i) {
            const auto&    inst{*insts[i]};
            const position p{before.seg, made[i]};
            note_definition(inst, p);
            if (derives(inst) && inst.result) {
                if (const auto base{base_of(inst.operands[0].local())}) {
                    derived_.insert_or_assign(*inst.result, *base);
                }
            }
            note_uses(inst, p);
        }
    }

    // Whether `address` can be remade before `before`: if not, everything is numbered afresh
    [[nodiscard]] auto has_room(position before, local_id address) -> bool {
        const auto needed{constant_path(address)->size() + 2};
        if (before.at - prior(before) > needed) { return true; }
        index();
        renumbered_ = true;
        return false;
    }

    // `address` remade just before `before`, with its base alloca moved there if it comes later
    auto address_at(position before, local_id address) -> local_id {
        const auto path{*constant_path(address)};
        const auto base{*base_of(address)};
        auto&      arena{segments()[before.seg]->arena()};

        std::vector<gsl::not_null<instruction*>> made;
        if (base.is_alloca() && !dominates(defs_.at(base), before)) {
            const auto def{defs_.at(base)};
            made.emplace_back(&at(def));
            erase(def);
        }
        auto from{base};
        for (const auto step : path) {
            auto copy{*step};
            copy.result = fn_.next_local_id();
            const auto operands{arena.make_span<value>(step->operands.size())};
            std::ranges::copy(step->operands, operands.begin());
            operands[0].data = from;
            copy.operands    = gsl::span<value>{operands.data(), operands.size()};
            made.emplace_back(arena.make<instruction>(copy));
            from = *copy.result;
        }
        if (!made.empty()) { insert(before, made); }
        return from;
    }

    // Every use of `from` uses `to` instead, which no `asm` output does as it fits a register
    auto replace(local_id from, local_id to) -> void {
        const auto rename{[&](value& v) {
            if (v.is_local() && v.local() == from) { v.data = to; }
        }};
        const auto base{*base_of(to)};

        // What is computed from `from` points into the new slot too
        std::vector<local_id> work{from};
        while (!work.empty()) {
            const auto id{work.back()};
            work.pop_back();
            const auto found{users_.find(id)};
            if (found == users_.end()) { continue; }
            for (const auto p : found->second) {
                const auto& user{at(p)};
                if (!derives(user) || !user.result || !user.operands[0].is_local() ||
                    user.operands[0].local() != id) {
                    continue;
                }
                derived_.insert_or_assign(*user.result, base);
                work.emplace_back(*user.result);
            }
        }

        auto users{std::exchange(users_[from], {})};
        for (const auto p : users) {
            auto& inst{at(p)};
            for (auto& operand : inst.operands) { rename(operand); }
            if (inst.kind == instruction_kind::STORE && inst.result == from) { inst.result = to; }
            if (inst.destination) { rename(*inst.destination); }
        }
        auto& gained{users_[to]};
        gained.insert(gained.end(), users.begin(), users.end());

        auto  moved{std::exchange(accesses_[from], {})};
        auto& accesses{accesses_[base]};
        for (auto& a : moved) {
            if (a.through == from) { a.through = to; }
            accesses.emplace_back(a);
        }
    }

    // Whether this function may return a `type` through a result slot
    [[nodiscard]] auto may_return_placed(const types::type& type) const -> bool {
        const auto sig{types::signature_of(fn_.get_type())};
        return options_.result_slot && !fn_.get_is_test() && sig &&
               is_placeable(sig->return_type) && types::is_same_unqualified(sig->return_type, type);
    }

    // The `ret` at `p` hands back what the result slot holds
    auto return_nothing(position p) -> void {
        auto& ret{at(p)};
        forget_uses(ret, p);
        ret.operands = {};
    }

    // `call` writes its result through `address` instead of handing it back
    auto write_through(position p, local_id address) -> void {
        auto& call{at(p)};
        forget_uses(call, p);
        defs_.erase(*call.result);
        def_inst_.erase(*call.result);
        call.destination = value{address, *call.type};
        call.result      = stdx::none;
        note_uses(call, p);
    }

    // The result slot, made with each `ret` of a value storing that value there first
    auto result_slot() -> local_id {
        if (const auto slot{fn_.get_result_slot()}) { return *slot; }
        const auto slot{fn_.make_result_slot()};
        for (usize s{0}; s < segments().size(); ++s) {
            const auto seg{segments()[s]};
            if (seg->get_instructions().empty()) { continue; }
            const auto& ret{*seg->get_instructions().back()};
            if (ret.kind != instruction_kind::RET || ret.operands.empty()) { continue; }
            const auto              returned{ret.operands[0]};
            const instruction_draft store{
                .kind           = instruction_kind::STORE,
                .type           = returned.type,
                .result         = slot,
                .operands       = {returned},
                .location       = ret.location,
                .scope          = ret.scope,
                .is_initializer = true,
            };
            const position at_ret{s, keys_[s].back()};
            return_nothing(at_ret);
            auto&               arena{seg->arena()};
            const gsl::not_null made{arena.make<instruction>(store.settle(arena))};
            insert(at_ret, {&made, 1});
        }
        return slot;
    }

    // The single instruction that reads the value `id`, none if it has another or none
    [[nodiscard]] auto only_user(local_id id) const -> stdx::option<position> {
        const auto found{users_.find(id)};
        if (found == users_.end() || found->second.size() != 1) { return stdx::none; }
        return found->second.front();
    }

    // Whether `store` writes `value` to a non-volatile place in a local or result slot
    [[nodiscard]] auto writes_place(const instruction& store, local_id value) const -> bool {
        if (store.kind != instruction_kind::STORE || store.is_volatile() || store.atomic_order ||
            store.operands.empty() || !store.operands[0].is_local() ||
            store.operands[0].local() != value) {
            return false;
        }
        const auto into{stored_to(store)};
        return into && base_of(*into) && constant_path(*into).has_value();
    }

    // Tries each copy once, saying whether any was rewritten
    auto rewrite_all() -> bool {
        bool changed{false};
        for (usize s{0}; s < keys_.size(); ++s) {
            for (position p{s, 0}; offset_of(p) < keys_[s].size(); ++p.at) {
                p.at = keys_[s][offset_of(p)];
                const auto& inst{at(p)};
                if (!is_candidate(inst)) { continue; }
                changed |= inst.kind == instruction_kind::CALL ? place_call(p) : place_load(p);
                if (std::exchange(renumbered_, false)) { return true; }
            }
        }
        return changed;
    }

    // `%v = call f()` whose only use initializes a fresh place or is returned
    auto place_call(position p) -> bool {
        const auto& call{at(p)};
        const auto  user{only_user(*call.result)};
        if (!user) { return false; }
        const auto& use{at(*user)};

        if (use.kind == instruction_kind::RET && may_return_placed(*call.type)) {
            // Nothing the call reads or anything before it touches the result slot
            if (const auto slot{fn_.get_result_slot()};
                slot && !fresh_at(region{.base = *slot, .steps = {}}, *user, p)) {
                return false;
            }
            return_nothing(*user);
            write_through(p, result_slot());
            return true;
        }

        if (!writes_place(use, *call.result) || user->seg != p.seg) { return false; }
        const auto into{*stored_to(use)};
        const auto place{region_of(into)};
        if (use.is_initializer ? !fresh_at(place, *user, p) : !assignable(place, *user, p)) {
            return false;
        }

        if (!has_room(p, into)) { return false; }
        erase(*user);
        write_through(p, address_at(p, into));
        return true;
    }

    // Whether `slot`'s bytes may move after `load`: its address only goes into holders read first
    [[nodiscard]] auto movable(local_id slot, position load) const -> bool {
        // Each value that may address the slot, each slot holding one, and what reads either
        ankerl::unordered_dense::set<local_id>                addresses{slot};
        ankerl::unordered_dense::set<local_id>                holders;
        ankerl::unordered_dense::map<usize, std::vector<u64>> touched;
        std::vector<local_id>                                 work{slot};
        const auto                                            reach{[&](local_id id) {
            if (addresses.insert(id).second) { work.emplace_back(id); }
        }};
        while (!work.empty()) {
            const auto id{work.back()};
            work.pop_back();
            const auto users{users_.find(id)};
            if (users == users_.end()) { continue; }
            for (const auto p : users->second) {
                if (p != load) { touched[p.seg].emplace_back(p.at); }
                const auto& inst{at(p)};
                bool        fits{true};
                for_each_use(inst, [&](local_id used, use_kind how) {
                    if (used != id || how == use_kind::ACCESS) { return; }
                    if (how == use_kind::ADDRESS) {
                        if (inst.result) { reach(*inst.result); }
                        return;
                    }
                    // An address stored into a slot of its own makes that slot a holder
                    const auto into{inst.kind == instruction_kind::STORE ? stored_to(inst)
                                                                         : stdx::none};
                    const auto holder{into ? base_of(*into) : stdx::none};
                    if (!holder || !holder->is_alloca() || *holder == slot || escapes(*holder)) {
                        fits = false;
                        return;
                    }
                    if (!holders.insert(*holder).second) { return; }
                    for (const auto& a : accesses_.at(*holder)) {
                        const auto& reader{at(a.where)};
                        if (reader.kind != instruction_kind::LOAD) { continue; }
                        if (a.where != load) { touched[a.where.seg].emplace_back(a.where.at); }
                        if (reader.result) { reach(*reader.result); }
                    }
                });
                if (!fits) { return false; }
            }
        }

        // Nothing touches the slot or a holder after the load, until the slot is made again
        const auto                         def{defs_.find(slot)};
        const auto                         touches_after{[&](usize s, u64 start, u64 end) {
            const auto found{touched.find(s)};
            return found != touched.end() &&
                   std::ranges::any_of(found->second, [&](u64 p) { return p > start && p < end; });
        }};
        std::vector<bool>                  visited(succs_.size(), false);
        std::vector<std::pair<usize, u64>> paths{{load.seg, load.at}};
        while (!paths.empty()) {
            const auto [s, start]{paths.back()};
            paths.pop_back();
            const bool remade{def != defs_.end() && def->second.seg == s && def->second.at > start};
            if (touches_after(
                    s, start, remade ? def->second.at : std::numeric_limits<u64>::max())) {
                return false;
            }
            if (remade) { continue; }
            for (const auto t : succs_[s]) {
                if (visited[t]) { continue; }
                visited[t] = true;
                paths.emplace_back(t, 0);
            }
        }
        return true;
    }

    // `%v = load %slot` of a slot done with once read, which a fresh place or `ret` takes over
    auto place_load(position p) -> bool {
        const auto& load{at(p)};
        if (load.is_volatile() || load.atomic_order || !load.operands[0].is_local()) {
            return false;
        }
        const auto slot{load.operands[0].local()};
        if (!slot.is_alloca()) { return false; }
        const auto slot_def{defs_.find(slot)};
        if (slot_def == defs_.end()) { return false; }
        const auto  from{slot_def->second};
        const auto& made{at(from)};
        const auto  user{only_user(*load.result)};
        if (!user || made.alignment || !made.type || made.type->is_volatile() ||
            !types::is_same_unqualified(*made.type, *load.type) || !movable(slot, p)) {
            return false;
        }
        const auto& use{at(*user)};

        if (use.kind == instruction_kind::RET && may_return_placed(*load.type)) {
            if (const auto result{fn_.get_result_slot()};
                result && !fresh_at(region{.base = *result, .steps = {}}, *user, from)) {
                return false;
            }
            return_nothing(*user);
            const auto result{result_slot()};
            replace(slot, result);
            fn_.move_variable(slot, result);
            erase(p);
            erase(from);
            return true;
        }

        if (!writes_place(use, *load.result) || user->seg != p.seg) { return false; }
        const auto into{*stored_to(use)};
        const auto place{region_of(into)};
        if (place.base == slot || (place.base.is_alloca() && at(defs_.at(place.base)).alignment)) {
            return false;
        }
        if (use.is_initializer ? !fresh_at(place, *user, from) : !assignable(place, *user, from)) {
            return false;
        }

        if (!has_room(from, into)) { return false; }
        // The place takes the slot's bytes from where the slot is made
        erase(*user);
        erase(p);
        const auto address{address_at(from, into)};
        replace(slot, address);
        fn_.move_variable(slot, address);
        erase(from);
        return true;
    }

    // Every `ret` returns one slot that escapes, read just before: the result slot is that slot
    auto place_returned_slot() -> void {
        if (fn_.get_result_slot()) { return; }
        stdx::option<local_id> slot;
        std::vector<position>  loads;
        std::vector<position>  rets;
        for (usize s{0}; s < segments().size(); ++s) {
            const auto& insts{segments()[s]->get_instructions()};
            if (insts.empty() || insts.back()->kind != instruction_kind::RET) { continue; }
            const auto& ret{*insts.back()};
            if (ret.operands.empty() || !ret.operands[0].is_local() || insts.size() < 2) { return; }
            const auto& load{*insts[insts.size() - 2]};
            if (load.kind != instruction_kind::LOAD || load.result != ret.operands[0].local() ||
                load.is_volatile() || !load.operands[0].is_local() ||
                !load.operands[0].local().is_alloca() || !only_user(*load.result)) {
                return;
            }
            const auto read{load.operands[0].local()};
            if (slot && *slot != read) { return; }
            slot = read;
            loads.emplace_back(position{s, keys_[s][insts.size() - 2]});
            rets.emplace_back(position{s, keys_[s].back()});
        }
        if (!slot || loads.empty() || !may_return_placed(*at(loads.front()).type)) { return; }
        const auto  from{defs_.at(*slot)};
        const auto& made{at(from)};
        if (made.alignment || !made.type || made.type->is_volatile() ||
            !types::is_same_unqualified(*made.type, *at(loads.front()).type)) {
            return;
        }

        const auto result{fn_.make_result_slot()};
        for (const auto ret : rets) { return_nothing(ret); }
        replace(*slot, result);
        fn_.move_variable(*slot, result);
        for (const auto load : loads) { erase(load); }
        erase(from);
    }

    // A `ret` storing what the result slot already holds stores nothing
    auto drop_self_copies() -> void {
        const auto slot{fn_.get_result_slot()};
        if (!slot) { return; }
        for (const auto seg : segments()) {
            auto& insts{seg->get_instructions()};
            for (usize i{1}; i < insts.size(); ++i) {
                const auto& store{*insts[i]};
                auto&       load{*insts[i - 1]};
                const bool  same{store.kind == instruction_kind::STORE && store.result == *slot &&
                                 load.kind == instruction_kind::LOAD && load.result &&
                                 !store.operands.empty() && store.operands[0].is_local() &&
                                 store.operands[0].local() == *load.result &&
                                 load.operands[0].is_local() && load.operands[0].local() == *slot};
                if (!same) { continue; }
                insts.erase(insts.begin() + static_cast<idiff>(i));
                insts.erase(insts.begin() + static_cast<idiff>(i - 1));
                --i;
            }
        }
    }

  private:
    function&         fn_;
    placement_options options_;
    // Whether the last attempt numbered every instruction afresh rather than rewrite
    bool renumbered_{false};

    // Each segment's instructions' places in its order, ascending
    std::vector<std::vector<u64>>                                             keys_;
    ankerl::unordered_dense::map<local_id, position>                          defs_;
    ankerl::unordered_dense::map<local_id, gsl::not_null<const instruction*>> def_inst_;
    ankerl::unordered_dense::map<local_id, local_id>                          derived_;
    ankerl::unordered_dense::map<local_id, std::vector<access>>               accesses_;
    ankerl::unordered_dense::map<local_id, std::vector<position>>             users_;
    std::vector<std::vector<usize>>                                           succs_;
    std::vector<usize>                                                        idom_;
    std::vector<usize>                                                        rpo_;
};

} // namespace

auto place_results(function& fn, placement_options options) -> void {
    PROFILE_FUNCTION();
    if (fn.get_segments().empty() || fn.get_linkage() == linkage::EXTERN) { return; }
    placer{fn, options}.run();
}

auto place_results(module_t& mod) -> void {
    PROFILE_FUNCTION();
    for (const auto fn : mod.get_functions()) { place_results(*fn); }
}

} // namespace ghoti::gir
