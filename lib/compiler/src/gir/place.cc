#include "compiler/gir/place.hh"

#include <algorithm>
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

#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/segment.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/callables.hh"
#include "compiler/sema/type/conversions.hh"

namespace ghoti::gir {

namespace {

// Where an instruction is: its segment's index and its index there
struct position {
    usize seg;
    usize at;

    [[nodiscard]] auto operator==(const position&) const -> bool = default;
};

[[nodiscard]] auto key_of(position p) -> u64 { return (static_cast<u64>(p.seg) << 32U) | p.at; }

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
[[nodiscard]] auto is_placeable(const sema::type& type) -> bool {
    if (type.is_volatile()) { return false; }
    switch (type.get_kind()) {
    case sema::type_kind::STRUCT:
    case sema::type_kind::UNION:
    case sema::type_kind::ARRAY:
    case sema::type_kind::FRAME:
    case sema::type_kind::CLOSURE: return true;
    default:                       return false;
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
        usize budget{0};
        for (const auto seg : fn_.get_segments()) { budget += seg->size(); }
        for (usize round{0}; round <= budget; ++round) {
            index();
            if (!rewrite_one()) { break; }
        }
        index();
        if (options_.result_slot && place_returned_slot()) { index(); }
        drop_self_copies();
    }

  private:
    [[nodiscard]] auto segments() -> std::vector<gsl::not_null<segment*>>& {
        return fn_.get_segments();
    }
    [[nodiscard]] auto at(position p) -> instruction& {
        return *segments()[p.seg]->get_instructions()[p.at];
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

    auto index() -> void {
        defs_.clear();
        def_inst_.clear();
        derived_.clear();
        accesses_.clear();
        users_.clear();
        escaped_.clear();
        auto& segs{segments()};
        for (usize s{0}; s < segs.size(); ++s) {
            const auto& insts{segs[s]->get_instructions()};
            for (usize i{0}; i < insts.size(); ++i) {
                const auto& inst{*insts[i]};
                if (inst.result && inst.kind != instruction_kind::STORE) {
                    defs_.insert_or_assign(*inst.result, position{s, i});
                    def_inst_.insert_or_assign(*inst.result, &inst);
                }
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
                for_each_use(*insts[i], [&](local_id id, use_kind how) {
                    users_[id].emplace_back(position{s, i});
                    const auto base{base_of(id)};
                    if (!base || how == use_kind::ADDRESS) { return; }
                    accesses_[*base].emplace_back(
                        access{.where = {s, i}, .through = id, .escapes = how == use_kind::ESCAPE});
                    if (how == use_kind::ESCAPE) { escaped_.insert(*base); }
                });
            }
        }
        dominators();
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
            if (s == to.seg && !(avoid && avoid->seg == s && avoid->at < to.at)) { return true; }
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
                const auto st{base.type ? base.type->get_data().as_opt<sema::types::struct_t>()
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
        auto& insts{segments()[p.seg]->get_instructions()};
        insts.erase(insts.begin() + static_cast<idiff>(p.at));
    }

    auto insert(position p, instruction& inst) -> void {
        auto& insts{segments()[p.seg]->get_instructions()};
        insts.insert(insts.begin() + static_cast<idiff>(p.at), &inst);
    }

    // `address` remade just before `before`, with its base alloca moved there if it comes later
    auto address_at(const instruction& before, local_id address) -> local_id {
        const auto path{*constant_path(address)};
        const auto base{*base_of(address)};
        if (base.is_alloca() && !dominates(defs_.at(base), position_of(before))) {
            const auto def{defs_.at(base)};
            auto&      alloca{at(def)};
            erase(def);
            index();
            insert(position_of(before), alloca);
            index();
        }

        auto  at_point{position_of(before)};
        auto& arena{segments()[at_point.seg]->arena()};
        auto  made{base};
        for (const auto step : path) {
            auto copy{*step};
            copy.result = fn_.next_local_id();
            const auto operands{arena.make_span<value>(step->operands.size())};
            std::ranges::copy(step->operands, operands.begin());
            operands[0].data = made;
            copy.operands    = gsl::span<value>{operands.data(), operands.size()};
            insert(at_point, *arena.make<instruction>(copy));
            ++at_point.at;
            made = *copy.result;
        }
        index();
        return made;
    }

    [[nodiscard]] auto position_of(const instruction& inst) -> position {
        auto& segs{segments()};
        for (usize s{0}; s < segs.size(); ++s) {
            const auto& insts{segs[s]->get_instructions()};
            for (usize i{0}; i < insts.size(); ++i) {
                if (insts[i].get() == &inst) { return position{s, i}; }
            }
        }
        UNREACHABLE("an instruction the placer moves is in its function");
    }

    // Every use of `from` uses `to` instead
    auto replace(local_id from, local_id to) -> void {
        for (const auto seg : segments()) {
            for (const auto inst : seg->get_instructions()) {
                for (auto& operand : inst->operands) {
                    if (operand.is_local() && operand.local() == from) { operand.data = to; }
                }
                if (inst->kind == instruction_kind::STORE && inst->result == from) {
                    inst->result = to;
                }
                if (inst->destination && inst->destination->is_local() &&
                    inst->destination->local() == from) {
                    inst->destination->data = to;
                }
            }
        }
    }

    // Whether this function may return a `type` through a result slot
    [[nodiscard]] auto may_return_placed(const sema::type& type) const -> bool {
        const auto sig{sema::signature_of(fn_.get_type())};
        return options_.result_slot && !fn_.get_is_test() && sig &&
               is_placeable(sig->return_type) && sema::is_same_unqualified(sig->return_type, type);
    }

    // The result slot, made with each `ret` of a value storing that value there first
    auto result_slot() -> local_id {
        if (const auto slot{fn_.get_result_slot()}) { return *slot; }
        const auto slot{fn_.make_result_slot()};
        for (const auto seg : segments()) {
            auto& insts{seg->get_instructions()};
            if (insts.empty()) { continue; }
            auto& ret{*insts.back()};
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
            auto& arena{seg->arena()};
            insts.insert(insts.end() - 1, arena.make<instruction>(store.settle(arena)));
            ret.operands = {};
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

    auto rewrite_one() -> bool {
        auto& segs{segments()};
        for (usize s{0}; s < segs.size(); ++s) {
            const auto& insts{segs[s]->get_instructions()};
            for (usize i{0}; i < insts.size(); ++i) {
                const auto& inst{*insts[i]};
                if (!inst.result || !inst.type || !is_placeable(*inst.type)) { continue; }
                if (inst.kind == instruction_kind::CALL && !inst.call_modifier &&
                    place_call(position{s, i})) {
                    return true;
                }
                if (inst.kind == instruction_kind::LOAD && place_load(position{s, i})) {
                    return true;
                }
            }
        }
        return false;
    }

    // `%v = call f()` whose only use initializes a fresh place or is returned
    auto place_call(position p) -> bool {
        auto&      call{at(p)};
        const auto user{only_user(*call.result)};
        if (!user) { return false; }
        auto& use{at(*user)};

        if (use.kind == instruction_kind::RET && may_return_placed(*call.type)) {
            // Nothing the call reads or anything before it touches the result slot
            if (const auto slot{fn_.get_result_slot()};
                slot && !fresh_at(region{.base = *slot, .steps = {}}, *user, p)) {
                return false;
            }
            use.operands = {};
            const auto slot{result_slot()};
            call.destination = value{slot, *call.type};
            call.result      = stdx::none;
            return true;
        }

        if (!writes_place(use, *call.result) || user->seg != p.seg) { return false; }
        const auto into{*stored_to(use)};
        const auto place{region_of(into)};
        if (use.is_initializer ? !fresh_at(place, *user, p) : !assignable(place, *user, p)) {
            return false;
        }

        erase(*user);
        index();
        const auto address{address_at(call, into)};
        call.destination = value{address, *call.type};
        call.result      = stdx::none;
        return true;
    }

    // Whether `slot`'s bytes may move after `load`: its address only goes into holders read first
    [[nodiscard]] auto movable(local_id slot, position load) const -> bool {
        // Each value that may address the slot, and each slot holding one
        ankerl::unordered_dense::set<local_id> addresses{slot};
        ankerl::unordered_dense::set<local_id> holders;
        ankerl::unordered_dense::set<u64>      touched;
        const auto&                            segs{fn_.get_segments()};
        for (bool changed{true}; changed;) {
            changed = false;
            for (usize s{0}; s < segs.size(); ++s) {
                const auto& insts{segs[s]->get_instructions()};
                for (usize i{0}; i < insts.size(); ++i) {
                    const auto& inst{*insts[i]};
                    bool        failed{false};
                    for_each_use(inst, [&](local_id id, use_kind how) {
                        const auto held{base_of(id)};
                        const bool reads_holder{held && holders.contains(*held) &&
                                                inst.kind == instruction_kind::LOAD};
                        if (reads_holder && inst.result && addresses.insert(*inst.result).second) {
                            changed = true;
                        }
                        if (reads_holder) { touched.insert(key_of(position{s, i})); }
                        if (!addresses.contains(id)) { return; }
                        touched.insert(key_of(position{s, i}));
                        if (how == use_kind::ADDRESS) {
                            if (inst.result && addresses.insert(*inst.result).second) {
                                changed = true;
                            }
                            return;
                        }
                        if (how == use_kind::ACCESS) { return; }
                        // An address stored into a slot of its own makes that slot a holder
                        const auto into{inst.kind == instruction_kind::STORE ? stored_to(inst)
                                                                             : stdx::none};
                        const auto holder{into ? base_of(*into) : stdx::none};
                        if (!holder || !holder->is_alloca() || *holder == slot ||
                            escaped_.contains(*holder)) {
                            failed = true;
                            return;
                        }
                        if (holders.insert(*holder).second) { changed = true; }
                    });
                    if (failed) { return false; }
                }
            }
        }

        // Nothing touches the slot or a holder after the load, until the slot is made again
        const auto def{defs_.find(slot)};
        touched.erase(key_of(load));
        std::vector<bool>                    visited(segs.size(), false);
        std::vector<std::pair<usize, usize>> work{{load.seg, load.at + 1}};
        while (!work.empty()) {
            const auto [s, start]{work.back()};
            work.pop_back();
            const auto& insts{segs[s]->get_instructions()};
            bool        remade{false};
            for (usize i{start}; i < insts.size(); ++i) {
                if (def != defs_.end() && def->second == position{s, i}) {
                    remade = true;
                    break;
                }
                if (touched.contains(key_of(position{s, i}))) { return false; }
            }
            if (remade) { continue; }
            for (const auto t : succs_[s]) {
                if (visited[t]) { continue; }
                visited[t] = true;
                work.emplace_back(t, 0);
            }
        }
        return true;
    }

    // `%v = load %slot` of a slot done with once read, which a fresh place or `ret` takes over
    auto place_load(position p) -> bool {
        auto& load{at(p)};
        if (load.is_volatile() || load.atomic_order || !load.operands[0].is_local()) {
            return false;
        }
        const auto slot{load.operands[0].local()};
        if (!slot.is_alloca()) { return false; }
        const auto slot_def{defs_.find(slot)};
        if (slot_def == defs_.end()) { return false; }
        auto& made{at(slot_def->second)};
        if (made.alignment || !made.type || made.type->is_volatile() ||
            !sema::is_same_unqualified(*made.type, *load.type) || !movable(slot, p)) {
            return false;
        }
        const auto user{only_user(*load.result)};
        if (!user) { return false; }
        auto& use{at(*user)};

        if (use.kind == instruction_kind::RET && may_return_placed(*load.type)) {
            if (const auto result{fn_.get_result_slot()};
                result &&
                !fresh_at(region{.base = *result, .steps = {}}, *user, slot_def->second)) {
                return false;
            }
            use.operands = {};
            const auto result{result_slot()};
            replace(slot, result);
            fn_.move_variable(slot, result);
            erase(position_of(load));
            erase(position_of(made));
            return true;
        }

        if (!writes_place(use, *load.result) || user->seg != p.seg) { return false; }
        const auto into{*stored_to(use)};
        const auto place{region_of(into)};
        if (place.base == slot || (place.base.is_alloca() && at(defs_.at(place.base)).alignment)) {
            return false;
        }
        const auto from{slot_def->second};
        if (use.is_initializer ? !fresh_at(place, *user, from) : !assignable(place, *user, from)) {
            return false;
        }

        // The place takes the slot's bytes from where the slot is made
        erase(*user);
        erase(p);
        index();
        const auto address{address_at(made, into)};
        replace(slot, address);
        fn_.move_variable(slot, address);
        erase(position_of(made));
        return true;
    }

    // Every `ret` returns one slot that escapes, read just before: the result slot is that slot
    auto place_returned_slot() -> bool {
        if (fn_.get_result_slot()) { return false; }
        stdx::option<local_id>    slot;
        std::vector<instruction*> loads;
        std::vector<instruction*> rets;
        for (const auto seg : segments()) {
            const auto& insts{seg->get_instructions()};
            if (insts.empty() || insts.back()->kind != instruction_kind::RET) { continue; }
            auto& ret{*insts.back()};
            if (ret.operands.empty() || !ret.operands[0].is_local() || insts.size() < 2) {
                return false;
            }
            auto& load{*insts[insts.size() - 2]};
            if (load.kind != instruction_kind::LOAD || load.result != ret.operands[0].local() ||
                load.is_volatile() || !load.operands[0].is_local() ||
                !load.operands[0].local().is_alloca() || !only_user(*load.result)) {
                return false;
            }
            const auto from{load.operands[0].local()};
            if (slot && *slot != from) { return false; }
            slot = from;
            loads.emplace_back(&load);
            rets.emplace_back(&ret);
        }
        if (!slot || loads.empty() || !may_return_placed(*loads.front()->type)) { return false; }
        const auto& made{at(defs_.at(*slot))};
        if (made.alignment || !made.type || made.type->is_volatile() ||
            !sema::is_same_unqualified(*made.type, *loads.front()->type)) {
            return false;
        }

        const auto result{fn_.make_result_slot()};
        for (const auto ret : rets) { ret->operands = {}; }
        replace(*slot, result);
        fn_.move_variable(*slot, result);
        for (const auto load : loads) { erase(position_of(*load)); }
        erase(position_of(made));
        return true;
    }

    // A `ret` storing what the result slot already holds stores nothing
    auto drop_self_copies() -> void {
        const auto slot{fn_.get_result_slot()};
        if (!slot) { return; }
        for (const auto seg : segments()) {
            auto& insts{seg->get_instructions()};
            for (usize i{1}; i < insts.size(); ++i) {
                auto&      store{*insts[i]};
                auto&      load{*insts[i - 1]};
                const bool same{store.kind == instruction_kind::STORE && store.result == *slot &&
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

    ankerl::unordered_dense::map<local_id, position>                          defs_;
    ankerl::unordered_dense::map<local_id, gsl::not_null<const instruction*>> def_inst_;
    ankerl::unordered_dense::map<local_id, local_id>                          derived_;
    ankerl::unordered_dense::map<local_id, std::vector<access>>               accesses_;
    ankerl::unordered_dense::map<local_id, std::vector<position>>             users_;
    ankerl::unordered_dense::set<local_id>                                    escaped_;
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
