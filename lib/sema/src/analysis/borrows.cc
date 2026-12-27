#include <algorithm>
#include <string>
#include <string_view>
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

#include "ast/id.hh"
#include "module/sema/error.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/kinds.hh"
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

[[nodiscard]] auto starts_with(const place_path& path, const place_path& prefix) -> bool {
    return prefix.size() <= path.size() &&
           std::ranges::equal(prefix, gsl::span{path}.first(prefix.size()));
}

// One local a place may lie in, and where
struct place_base {
    inst_id                        root;
    place_path                     path{};
    std::vector<stdx::option<u32>> slots{}; // which of the root's slots each of the place's is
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
};

struct loan {
    inst_id        made;
    place_base     of;
    bool           through{false}; // of what a borrow reaches, which its local doesn't end
    stdx::opt_size payload{};
};

enum class ending_kind : u8 {
    SCOPE,
    MOVED,
    REPLACED, // the union holding it was given another value
};

struct ending {
    ending_kind why;
    inst_id     at;

    [[nodiscard]] auto operator==(const ending&) const noexcept -> bool = default;
};

struct path_state {
    ankerl::unordered_dense::map<inst_id, slot_loans> held;
    ankerl::unordered_dense::map<u32, ending>         ended;

    [[nodiscard]] auto operator==(const path_state&) const -> bool = default;
};

// None where no path arrives
using flow_state = stdx::option<path_state>;

[[nodiscard]] auto join(flow_state a, const flow_state& b) -> flow_state {
    if (!a) { return b; }
    if (!b) { return a; }
    for (const auto& [local, slots] : b->held) {
        auto& mine{a->held[local]};
        if (mine.size() < slots.size()) { mine.resize(slots.size()); }
        for (usize i{0}; i < slots.size(); ++i) { add_loans(mine[i], slots[i]); }
    }
    // What ended on one path has ended
    for (const auto& [id, how] : b->ended) { a->ended.try_emplace(id, how); }
    return a;
}

// Forgets the endings of loans nothing holds any more, which another path may have made again
auto settle(flow_state& state, const slot_loans& yielded = {}) -> void {
    if (!state || state->ended.empty()) { return; }
    auto live{all_of(yielded)};
    for (const auto& [local, slots] : state->held) {
        for (const auto& slot : slots) { add_loans(live, slot); }
    }
    std::erase_if(state->ended, [&](const auto& entry) {
        return !std::ranges::binary_search(live, entry.first);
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
    case tag::probe:          return true;
    default:                  return false;
    }
}

[[nodiscard]] constexpr auto is_local(tag t) noexcept -> bool {
    return t == tag::alloc_mut || t == tag::let_value || t == tag::param || t == tag::bind;
}

[[nodiscard]] constexpr auto borrows(modifier how) noexcept -> bool {
    return how == modifier::REF || how == modifier::MUT_REF || how == modifier::POLY_REF;
}

} // namespace

// Walks a function's analyzed body in order, tracking which borrows each local may carry
class borrow_check {
  public:
    explicit borrow_check(analyzer& a) noexcept
        : a_{a}, mod_{a.mod()}, regions_{a.comp_},
          level_{a.comp_.ctx().warnings.of(sema::error::BORROW_OUTLIVED)} {}

    auto run(gsl::span<const inst_id> body) -> void { DISCARD(walk(body, path_state{})); }

  private:
    struct walked {
        flow_state state;
        slot_loans yielded{};
    };

    // A construct whose captures a `bind` inside it takes, and what each is taken from
    struct capture_source {
        std::vector<ref> from;
        bool             iterates{false};
    };

    // A block or loop a `break` or `continue` may leave for, and how many bodies were open there
    struct jump_target {
        inst_id inst;
        usize   open;
    };

  private:
    [[nodiscard]] auto type_of(ref r) const -> stdx::option<const types::type&> {
        return a_.type_held(r);
    }
    [[nodiscard]] auto slot_count(const types::type& t) -> usize {
        return regions_.slots_of(t).size();
    }

    template <typename OnRef, typename OnBody>
    auto each_operand(inst_id inst, const OnRef& on_ref, const OnBody& on_body) const -> void {
        uir::each_operand(mod_, inst, on_ref, on_body);
    }

    // Follows `t`'s references to what a field or an element is taken from
    auto deref(lent_place& p) -> void {
        if (const auto pointer{p.type->get_data().as_opt<types::pointer>()}) {
            p.raw  = true;
            p.type = &pointer->underlying;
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

    // Goes through the borrow in the place's first slot, to `reached`
    auto enter_borrow(lent_place& p, const types::type& reached, std::string_view step) -> void {
        const auto loans{first_slot(p)};
        for (auto& base : p.bases) {
            base.path.emplace_back(step);
            if (!base.slots.empty()) { base.slots.erase(base.slots.begin()); }
        }
        // Whatever is lent is reached under its own name too
        const auto count{slot_count(reached)};
        for (const auto id : loans) {
            auto lent{loans_[id].of};
            lent.slots.resize(count);
            p.bases.emplace_back(std::move(lent));
        }
        p.via.emplace_back(loans);
        p.through = true;
        p.payload.reset();
        p.type = &reached;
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

        const auto from{slots_within(*p.type, *index)};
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
            const auto found{std::ranges::find_if(own, [&](const comp::region_term& held) {
                return unnamed ? held.what == kind::HIDDEN : held.same_region(term);
            })};
            out.emplace_back(found == own.end()
                                 ? stdx::option<u32>{}
                                 : stdx::option<u32>{static_cast<u32>(found - own.begin())});
        }
        return out;
    }

    [[nodiscard]] auto element_of(lent_place p) -> stdx::option<lent_place> {
        if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
        const auto& data{p.type->get_data()};
        if (const auto array{data.as_opt<types::array>()}) {
            for (auto& base : p.bases) { base.path.emplace_back(ELEMENT); }
            p.type = &array->underlying;
            return p;
        }
        if (const auto slice{data.as_opt<types::slice>()}) {
            enter_borrow(p, slice->underlying, ELEMENT);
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
        const auto inst{as_inst(r)};
        const auto type{type_of(r)};
        if (!inst || !type) { return stdx::none; }
        switch (mod_.tag_of(*inst)) {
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
        case tag::elem_ptr:
            if (auto base{place_of(*a_.record(*inst).ref_field())}) {
                if (auto element{element_of(std::move(*base))}) { return element; }
            }
            break;
        case tag::elem_val:
            if (auto base{place_of(mod_.data_of(*inst).bin.lhs)}) {
                if (auto element{element_of(std::move(*base))}) { return element; }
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
        const auto type{mod_.tag_of(root) == tag::param ? type_of(inst_ref(root))
                                                        : stdx::option<const types::type&>{}};
        if (!type) { return stdx::none; }
        return state_.held.emplace(root, slot_loans(slot_count(*type))).first->second;
    }

    [[nodiscard]] auto held_by(inst_id root) const -> stdx::option<const slot_loans&> {
        if (const auto found{state_.held.find(root)}; found != state_.held.end()) {
            return found->second;
        }
        if (const auto found{made_.find(root)}; found != made_.end()) { return found->second; }
        return stdx::none;
    }

    // The loans each slot of the value at `p` may carry
    [[nodiscard]] auto loans_at(const lent_place& p) -> slot_loans {
        slot_loans out(slot_count(*p.type));
        for (const auto& base : p.bases) {
            const auto held{held_by(base.root)};
            if (!held) { continue; }
            for (usize i{0}; i < out.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (slot && *slot < held->size()) { add_loans(out[i], (*held)[*slot]); }
            }
        }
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
        // A temporary lives as long as what it is lent to needs
        if (!is_local(mod_.tag_of(own.root)) || (p.through && !p.payload)) { return out; }
        const auto key{(u64{std::to_underlying(at)} << 32U) | part};
        const auto [known, fresh]{loan_ids_.try_emplace(key, static_cast<u32>(loans_.size()))};
        if (fresh) {
            loans_.emplace_back<loan>(
                {.made = at, .of = own, .through = p.through, .payload = p.payload});
        }
        // Made again in a loop's next turn, it is a new one
        state_.ended.erase(known->second);
        add_loans(out, {known->second});
        return out;
    }

    auto end_loans(ending how, const auto& which) -> void {
        for (u32 id{0}; id < loans_.size(); ++id) {
            if (which(loans_[id])) { state_.ended.try_emplace(id, how); }
        }
    }

    // Ends the locals `body` declares, and what was lent of them
    auto end_scope(gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            if (!is_local(mod_.tag_of(inst))) { continue; }
            end_loans({ending_kind::SCOPE, inst},
                      [&](const loan& l) { return !l.through && l.of.root == inst; });
        }
        // A local that is gone holds nothing
        for (const auto inst : body) { state_.held.erase(inst); }
    }

    // What `from` carries, laid out for a type with `count` slots
    [[nodiscard]] static auto adapt(slot_loans from, usize count) -> slot_loans {
        if (from.size() == count) { return from; }
        slot_loans out;
        out.assign(count, all_of(from));
        return out;
    }

    // Writes `loans` where `p` is, in place of what was there when that is known to be all of it
    auto write(const lent_place& p, const slot_loans& loans) -> void {
        const bool elements{std::ranges::any_of(p.bases, [](const place_base& base) {
            return std::ranges::contains(base.path, ELEMENT);
        })};
        const bool whole{!p.through && !p.raw && !elements};
        for (const auto& base : p.bases) {
            const auto held{held_mut(base.root)};
            if (!held) { continue; }
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (!slot || *slot >= held->size()) { continue; }
                // Another field may share the slot, unless the local is all there is to it
                if (whole && base.path.empty()) {
                    (*held)[*slot] = loans[i];
                } else {
                    add_loans((*held)[*slot], loans[i]);
                }
            }
        }
    }

    auto use(inst_id at, const loan_set& loans) -> void {
        for (const auto id : loans) {
            const auto ended{state_.ended.find(id)};
            if (ended != state_.ended.end()) { report(id, at, ended->second); }
        }
    }
    auto use(inst_id at, const slot_loans& loans) -> void {
        for (const auto& slot : loans) { use(at, slot); }
    }
    // Going through a borrow uses it, whatever is then done with what it reaches
    auto use_way(inst_id at, const lent_place& p) -> void {
        for (const auto& borrow : p.via) { use(at, borrow); }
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
        for (usize i{0}; i < body.size(); ++i) {
            const auto inst{body[i]};
            const auto t{mod_.tag_of(inst)};
            if (t == tag::str) { continue; }
            if (t == tag::yield) {
                auto yielded{loans_of(mod_.data_of(inst).un.operand)};
                end_scope(body);
                return {.state = std::move(state_), .yielded = std::move(yielded)};
            }
            if (is_nested(t)) { continue; }
            // Sema stops at what nothing reaches, such as code after a call that never returns
            if (!a_.values_.contains(inst)) { return {}; }
            next_ = i + 1 < body.size() ? stdx::option<inst_id>{body[i + 1]} : stdx::none;
            if (!step(inst, t) || a_.path_ends_.contains(inst)) { return {}; }
        }
        end_scope(body);
        return {.state = std::move(state_)};
    }

    // Gives `inst` the loans it carries, laid out for its own type
    auto make(inst_id inst, slot_loans loans) -> void {
        const auto type{type_of(inst_ref(inst))};
        // What gets its type from where it goes is laid out there
        made_.insert_or_assign(inst, adapt(std::move(loans), type ? slot_count(*type) : 1));
    }
    auto hold(inst_id local, slot_loans loans) -> void {
        const auto type{type_of(inst_ref(local))};
        if (!type) { return; }
        state_.held.insert_or_assign(local, adapt(std::move(loans), slot_count(*type)));
    }

    // Whether anything goes on after `inst`
    [[nodiscard]] auto step(inst_id inst, tag t) -> bool {
        const auto& d{mod_.data_of(inst)};
        switch (t) {
        case tag::alloc_mut: hold(inst, {}); return true;
        case tag::let_value: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            const auto init{rec.ref_field()};
            const auto type{type_of(inst_ref(inst))};
            hold(inst, init && type ? value_for(inst, *init, *type) : slot_loans{});
            return true;
        }
        case tag::bind:      bind(inst); return true;
        case tag::store:     store(inst, d.bin.lhs, d.bin.rhs); return true;
        case tag::load:
        case tag::deref:
        case tag::field_val:
        case tag::elem_val:  {
            const auto p{place_of(inst_ref(inst))};
            if (!p) { return true; }
            const auto loans{loans_at(*p)};
            const bool dropped{next_ && mod_.tag_of(*next_) == tag::discard};
            use_way(inst, *p);
            if (!dropped) { use(inst, loans); }
            made_.insert_or_assign(inst, loans);
            return true;
        }
        case tag::field_ptr:
        case tag::elem_ptr:
            if (const auto p{place_of(inst_ref(inst))}) { use_way(inst, *p); }
            return true;
        case tag::move: {
            const auto p{place_of(d.un.operand)};
            if (!p) { return true; }
            made_.insert_or_assign(inst, use_place_value(inst, *p));
            if (p->through) { return true; }
            const auto& own{p->bases.front()};
            end_loans({ending_kind::MOVED, inst}, [&](const loan& l) {
                return !l.through && l.of.root == own.root && starts_with(l.of.path, own.path);
            });
            return true;
        }
        case tag::ref_of: {
            const auto operand{*a_.record(inst).ref_field()};
            const auto type{type_of(inst_ref(inst))};
            const auto p{place_of(operand)};
            if (!p || !type || type->get_kind() != types::type_kind::REFERENCE) { return true; }
            make(inst, borrowed(inst, *p));
            return true;
        }
        case tag::address_of:
            if (const auto p{place_of(*a_.record(inst).ref_field())}) { use_way(inst, *p); }
            return true;
        case tag::slice: {
            auto p{place_of(*a_.record(inst).ref_field())};
            if (!p) { return true; }
            if (p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
            use_way(inst, *p);
            const bool views{p->type->get_kind() == types::type_kind::ARRAY};
            make(inst, views ? borrowed(inst, *p) : use_place_value(inst, *p));
            return true;
        }
        case tag::closure:         capture(inst); return true;
        case tag::call:            call(inst, false); return true;
        case tag::field_call:      call(inst, true); return true;
        case tag::init_struct:
        case tag::init_array:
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
            auto       taken{walk(then_body, before)};
            auto       other{walk(else_body, before)};
            if (t == tag::unwrap_branch) { captured_from_.pop_back(); }
            return arrive(inst, {std::move(taken), std::move(other)});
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
            targets_.emplace_back<jump_target>({inst, open_.size()});
            auto out{walk(rec.body_field(), std::move(state_))};
            targets_.pop_back();
            return arrive(inst, {std::move(out), take(breaks_, inst)});
        }
        case tag::release: {
            const auto after{state_};
            auto       out{walk(a_.record(inst).body_field(), state_)};
            return arrive(inst, {std::move(out), walked{.state = after}});
        }
        case tag::break_to: {
            auto value{loans_of(d.bin.rhs)};
            leave(breaks_, *as_inst(d.bin.lhs), std::move(value));
            return false;
        }
        case tag::repeat:       leave(repeats_, *as_inst(d.un.operand), {}); return false;
        case tag::ret:
        case tag::ret_residual: return_loans(inst, loans_of(d.un.operand)); return false;
        case tag::unreachable:  return false;
        case tag::loop:         return loop(inst);
        case tag::for_iter:     return for_loop(inst);
        case tag::match:        return match(inst);
        case tag::discard:      return true;
        default:                break;
        }

        // Anything else uses what it is given, and may keep all of it in what it makes
        slot_loans given;
        each_operand(
            inst,
            [&](ref r) {
                for (auto& slot : use_value(inst, r)) { given.emplace_back(std::move(slot)); }
            },
            [](auto) {});
        flow_state out{state_};
        each_operand(
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> nested) {
                const auto before{state_};
                out    = join(std::move(out), walk(nested, before).state);
                state_ = before;
            });
        state_ = std::move(*out);
        make(inst, std::move(given));
        return true;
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

    // Goes on from the paths that arrive after `inst`, whose value is what any of them gave
    [[nodiscard]] auto arrive(inst_id inst, std::vector<walked> paths) -> bool {
        flow_state out;
        slot_loans value;
        for (auto& path : paths) {
            if (!path.state) { continue; }
            settle(path.state, path.yielded);
            out = join(std::move(out), path.state);
            if (value.size() < path.yielded.size()) { value.resize(path.yielded.size()); }
            for (usize i{0}; i < path.yielded.size(); ++i) { add_loans(value[i], path.yielded[i]); }
        }
        if (!out) { return false; }
        state_ = std::move(*out);
        make(inst, std::move(value));
        return true;
    }

    using pending = ankerl::unordered_dense::map<inst_id, walked>;

    auto leave(pending& jumps, inst_id target, slot_loans value) -> void {
        const auto to{std::ranges::find(targets_, target, &jump_target::inst)};
        const auto from{to == targets_.end() ? 0UZ : to->open};
        for (usize i{from}; i < open_.size(); ++i) { end_scope(open_[i]); }
        auto&      arrived{jumps[target]};
        flow_state from_here{std::move(state_)};
        settle(from_here, value);
        arrived.state = join(std::move(arrived.state), from_here);
        if (arrived.yielded.size() < value.size()) { arrived.yielded.resize(value.size()); }
        for (usize i{0}; i < value.size(); ++i) { add_loans(arrived.yielded[i], value[i]); }
    }

    [[nodiscard]] static auto take(pending& jumps, inst_id target) -> walked {
        const auto it{jumps.find(target)};
        if (it == jumps.end()) { return {}; }
        auto arrived{std::move(it->second)};
        jumps.erase(it);
        return arrived;
    }

    // The function's locals end as it returns, so nothing it gives may borrow from them
    auto return_loans(inst_id at, const slot_loans& given) -> void {
        use(at, given);
        for (const auto id : all_of(given)) {
            if (loans_[id].through || state_.ended.contains(id)) { continue; }
            report(id, at, stdx::none);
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
        const auto loans{value_for(at, rhs, *p->type)};
        use_way(at, *p);

        // Giving a union a new value leaves nothing for a borrow of its payload to see
        if (!p->raw) {
            end_loans({ending_kind::REPLACED, at}, [&](const loan& l) {
                return l.payload && std::ranges::any_of(p->bases, [&](const place_base& base) {
                           return base.root == l.of.root && base.path.size() <= *l.payload &&
                                  starts_with(l.of.path, base.path);
                       });
            });
        }
        write(*p, loans);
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
        auto        p{place_of(from)};
        if (!p || !type) { return hold(inst, {}); }

        if (source.iterates) {
            // An item an iterator gives may borrow whatever the iterator does
            if (auto element{element_of(*p)}) {
                p = std::move(element);
            } else {
                return hold(inst, adapt({all_of(loans_at(*p))}, slot_count(*type)));
            }
        } else {
            if (p->type->get_kind() == types::type_kind::REFERENCE) { deref(*p); }
            const auto un{p->type->get_data().as_opt<types::union_t>()};
            if (un && !un->is_untagged) {
                p->payload = p->bases.front().path.size();
                for (auto& base : p->bases) { base.path.emplace_back(ELEMENT); }
            }
        }
        if (!borrows(how)) { return hold(inst, loans_at(*p)); }
        const auto reached{types::pointee_of(*type)};
        auto       held{borrowed(inst, *p)};
        // The payload's own slots come after the borrow of it
        auto inner{adapt({held.begin() + 1, held.end()}, reached ? slot_count(*reached) : 0)};
        inner.insert(inner.begin(), std::move(held.front()));
        hold(inst, std::move(inner));
    }

    auto capture(inst_id inst) -> void {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        slot_loans out;
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto captured{*rec.ref_field()};
            const auto how{rec.u32_field()};
            rec.skip_str();
            const auto p{place_of(captured)};
            if (!p) { continue; }
            const bool lent{(how & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED)) != 0};
            const auto loans{lent ? borrowed(inst, *p, i) : use_place_value(inst, *p)};
            out.insert(out.end(), loans.begin(), loans.end());
        }
        make(inst, std::move(out));
    }

    // The fields a `T{ .a = x }`, a `.{ .a = x }` or a tuple's `.{ x, y }` gives, in order
    [[nodiscard]] auto fields_given(inst_id init) const
        -> std::vector<std::pair<std::string, ref>> {
        std::vector<std::pair<std::string, ref>> out;
        auto                                     rec{a_.record(init)};
        rec.skip_ref();
        if (mod_.tag_of(init) == tag::init_array) {
            for (const auto value : rec.refs_field()) {
                out.emplace_back(fmt::format("{}", out.size()), value);
            }
            return out;
        }
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto name{rec.str_field()};
            out.emplace_back(name, *rec.ref_field());
        }
        return out;
    }

    // Adds what a literal's fields carry to the slots of `type` each one fills
    auto fill(inst_id init, const types::type& type, slot_loans& out) -> void {
        const auto& data{type.get_data()};
        const auto  st{data.as_opt<types::struct_t>()};
        const auto  un{data.as_opt<types::union_t>()};
        for (const auto& [name, value] : fields_given(init)) {
            const auto index{st   ? index_of(st->field_names, name)
                             : un ? index_of(un->field_names, name)
                                  : stdx::none};
            const auto field{!index ? stdx::none : st ? st->fields[*index] : un->fields[*index]};
            if (!field) {
                const auto all{all_of(use_value(init, value))};
                for (auto& slot : out) { add_loans(slot, all); }
                continue;
            }
            const auto to{slots_within(type, *index)};
            const auto laid{value_for(init, value, *field)};
            for (usize s{0}; s < to.size() && s < laid.size(); ++s) {
                if (to[s] && *to[s] < out.size()) { add_loans(out[*to[s]], laid[s]); }
            }
        }
    }

    // What `r` carries once it is a `type`, which a `.{ ... }` with no type of its own becomes
    [[nodiscard]] auto value_for(inst_id at, ref r, const types::type& type) -> slot_loans {
        const auto inst{as_inst(r)};
        const auto t{inst ? mod_.tag_of(*inst) : tag::str};
        const bool literal{t == tag::init_struct || t == tag::init_array};
        if (!literal || type.get_kind() == types::type_kind::ARRAY) {
            return adapt(use_value(at, r), slot_count(type));
        }
        slot_loans out(slot_count(type));
        fill(*inst, type, out);
        return out;
    }

    auto init_struct(inst_id inst, tag t) -> void {
        const auto type{type_of(inst_ref(inst))};
        if (!type || type->get_kind() == types::type_kind::ARRAY) {
            // Laid out where its type is known
            loan_set all;
            for (const auto& [name, value] : fields_given(inst)) {
                add_loans(all, all_of(use_value(inst, value)));
            }
            const auto count{type ? slot_count(*type) : 1};
            made_.insert_or_assign(inst, slot_loans(count, all));
            return;
        }
        slot_loans out(slot_count(*type));
        if (t == tag::with_init) {
            out = adapt(use_value(inst, *a_.record(inst).ref_field()), out.size());
        }
        fill(inst, *type, out);
        made_.insert_or_assign(inst, std::move(out));
    }

    // One argument of a call, borrowed first where its parameter takes a reference to it
    struct argument {
        slot_loans               loans;
        stdx::option<lent_place> at{};
    };

    [[nodiscard]] auto argument_of(inst_id call, ref r, u32 index, bool lent) -> argument {
        auto p{place_of(r)};
        if (!lent || !p || p->type->get_kind() == types::type_kind::REFERENCE) {
            return {.loans = use_value(call, r), .at = p};
        }
        // `p.method()` lends what the pointer points to
        if (index == 0 && p->type->get_kind() == types::type_kind::POINTER) { deref(*p); }
        auto loans{borrowed(call, *p, index)};
        // The call may read whatever it is lent
        use(call, loans);
        return {.loans = std::move(loans), .at = p};
    }

    auto call(inst_id inst, bool method) -> void {
        auto             rec{a_.record(inst)};
        std::vector<ref> written;
        const auto       callee{*rec.ref_field()};
        if (method) { rec.skip_str().skip_u32(); }
        rec.skip_ref();
        for (const auto arg : rec.refs_field()) { written.emplace_back(arg); }
        const bool packed{
            std::ranges::any_of(rec.words_field(), [](u32 bits) { return bits != 0; })};

        const auto target{a_.callees_.find(inst)};
        const auto fn{target == a_.callees_.end() ? stdx::option<const instance&>{}
                                                  : stdx::option<const instance&>{*target->second}};
        const auto sig{fn ? regions_.known_signature(*fn) : stdx::none};

        std::vector<argument> args;
        const auto            receiver{a_.receiver_uses_.find(inst)};
        const bool            has_receiver{method && receiver != a_.receiver_uses_.end()};
        if (has_receiver) {
            args.emplace_back(argument_of(inst, callee, 0, borrows(receiver->second)));
        } else {
            use(inst, loans_of(callee));
        }
        for (const auto arg : written) {
            const bool lent{a_.borrowed_args_.contains(analyzer::borrowed_key(inst, arg))};
            args.emplace_back(argument_of(inst, arg, static_cast<u32>(args.size()), lent));
        }

        const auto type{type_of(inst_ref(inst))};
        const auto count{type ? slot_count(*type) : 0};
        if (!sig || packed || args.size() != sig->params.size()) {
            // Whatever is called, its result can't borrow from more than it was given
            if (as_inst(callee) && mod_.tag_of(*as_inst(callee)) == tag::implicit_access &&
                args.size() == 1) {
                // `.some(x)` holds just what `x` does
                make(inst, std::move(args.front().loans));
                return;
            }
            loan_set all{all_of(loans_of(callee))};
            for (const auto& arg : args) { add_loans(all, all_of(arg.loans)); }
            make(inst, {all});
            return;
        }

        std::vector<loan_set> by_region(sig->regions.size());
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig->params[i]};
            const auto  laid{lay_argument(args[i].loans, param.slots.size())};
            for (usize s{0}; s < param.regions.size(); ++s) {
                add_loans(by_region[param.regions[s]], laid[s]);
            }
        }
        const auto reaching{[&](u32 wanted) {
            loan_set out;
            for (u32 region{0}; region < by_region.size(); ++region) {
                if (sig->flows(region, wanted)) { add_loans(out, by_region[region]); }
            }
            return out;
        }};

        // What one argument lends may be kept by another the call can write to
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig->params[i]};
            if (!args[i].at || param.slots.size() < 2 || !is_writable(param)) { continue; }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            slot_loans kept;
            for (usize s{1}; s < param.regions.size(); ++s) {
                kept.emplace_back(reaching(param.regions[s]));
            }
            if (kept.size() == slot_count(*p.type)) { keep(p, kept); }
        }

        if (!type) { return; }
        slot_loans result;
        for (const auto& wanted : sig->result) {
            auto& slot{result.emplace_back()};
            for (const auto region : wanted) { add_loans(slot, reaching(region)); }
        }
        made_.insert_or_assign(inst, adapt(std::move(result), count));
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

    // Adds `loans` to what `p` holds, wherever it may be
    auto keep(const lent_place& p, const slot_loans& loans) -> void {
        for (const auto& base : p.bases) {
            const auto held{held_mut(base.root)};
            if (!held) { continue; }
            for (usize i{0}; i < loans.size() && i < base.slots.size(); ++i) {
                const auto slot{base.slots[i]};
                if (slot && *slot < held->size()) { add_loans((*held)[*slot], loans[i]); }
            }
        }
    }

    // What `while (x) |v|` unwraps
    [[nodiscard]] auto tested_value(gsl::span<const inst_id> cond) const -> ref {
        return mod_.data_of(cond.back()).un.operand;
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
        // Each turn only adds loans and endings, of which a body makes so many
        while (true) {
            auto state{head};
            if (has_cond && !do_while) { tested = state = walk(cond, std::move(state)).state; }
            if (unwraps) { captured_from_.emplace_back<capture_source>({{tested_value(cond)}}); }
            state = walk(body, std::move(state)).state;
            if (unwraps) { captured_from_.pop_back(); }
            state = walk(cont, join(std::move(state), take(repeats_, inst).state)).state;
            if (has_cond && do_while) { tested = state = walk(cond, std::move(state)).state; }
            settle(state);
            auto next{join(head, state)};
            if (next == head) { break; }
            head = std::move(next);
        }
        targets_.pop_back();

        if (unwraps) { captured_from_.emplace_back<capture_source>({{tested_value(cond)}}); }
        auto out{has_cond ? walk(else_body, tested) : walked{}};
        if (unwraps) { captured_from_.pop_back(); }
        return arrive(inst, {std::move(out), take(breaks_, inst)});
    }

    [[nodiscard]] auto for_loop(inst_id inst) -> bool {
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        const auto body{rec.body_field()};
        const auto else_body{rec.body_field()};
        for (const auto walked_over : iterables) { DISCARD(use_value(inst, walked_over)); }

        const flow_state in{std::move(state_)};
        flow_state       head{in};
        targets_.emplace_back<jump_target>({inst, open_.size()});
        captured_from_.emplace_back<capture_source>(
            {.from = {iterables.begin(), iterables.end()}, .iterates = true});
        while (true) {
            auto last{join(walk(body, head).state, take(repeats_, inst).state)};
            settle(last);
            auto next{join(head, last)};
            if (next == head) { break; }
            head = std::move(next);
        }
        captured_from_.pop_back();
        targets_.pop_back();
        return arrive(inst, {walk(else_body, head), take(breaks_, inst)});
    }

    [[nodiscard]] auto match(inst_id inst) -> bool {
        auto             rec{a_.record(inst)};
        std::vector<ref> subjects;
        if (const auto only{rec.ref_field()}) { subjects.emplace_back(*only); }
        rec.skip_u32();
        const auto listed{rec.count()};
        for (u32 i{0}; i < listed; ++i) {
            subjects.emplace_back(*rec.ref_field());
            rec.skip_str();
        }
        rec.skip_index();
        for (const auto subject : subjects) {
            if (const auto p{place_of(subject)}) { use_way(inst, *p); }
        }

        const auto before{state_};
        captured_from_.emplace_back<capture_source>({.from = std::move(subjects)});
        std::vector<walked> arms;
        const auto          count{rec.count()};
        for (u32 i{0}; i < count; ++i) {
            rec.skip_refs();
            const auto pattern{rec.body_field()};
            const auto guard{rec.body_field()};
            const auto body{rec.body_field()};
            state_ = before;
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

    auto report(u32 id, inst_id at, stdx::option<ending> how) -> void {
        if (level_ == sema::warning_level::ALLOW || !reported_.insert(id).second) { return; }
        const auto&                  lent{loans_[id]};
        const auto                   name{fmt::format("`{}`", a_.record(lent.of.root).str_field())};
        auto                         message{[&] {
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
            case ending_kind::REPLACED:
                return fmt::format("This uses a borrow of what {} held, after it was given another "
                                   "value",
                                   name);
            }
            return std::string{};
        }()};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(lent.made), fmt::format("{} is borrowed here", name)));
        if (how && how->why != ending_kind::SCOPE) {
            notes.emplace_back(a_.comp_.located_note(
                a_.u_,
                mod_.src_of(how->at),
                fmt::format("{} is {} here",
                            name,
                            how->why == ending_kind::MOVED ? "moved" : "given another value")));
        } else {
            notes.emplace_back(a_.comp_.located_note(
                a_.u_, mod_.src_of(lent.of.root), fmt::format("{} is declared here", name)));
        }
        a_.comp_.report_warning(a_.u_,
                                mod_.src_of(at),
                                sema::error::BORROW_OUTLIVED,
                                std::move(message),
                                std::move(notes));
    }

  private:
    analyzer&           a_;
    const module_t&     mod_;
    comp::region_slots  regions_;
    sema::warning_level level_;
    path_state          state_;
    std::vector<loan>   loans_;
    // Each loan by the instruction that lends, and which of its parts
    ankerl::unordered_dense::map<u64, u32> loan_ids_;
    // What each instruction's own value carries, on the path being walked
    ankerl::unordered_dense::map<inst_id, slot_loans> made_;
    std::vector<gsl::span<const inst_id>>             open_;
    std::vector<jump_target>                          targets_;
    std::vector<capture_source>                       captured_from_;
    pending                                           breaks_;
    pending                                           repeats_;
    stdx::option<inst_id>                             next_;
    ankerl::unordered_dense::set<u32>                 reported_;
};

auto analyzer::check_borrows(gsl::span<const inst_id> body) -> void {
    PROFILE_FUNCTION();
    if (comp_.ctx().warnings.of(sema::error::BORROW_OUTLIVED) == sema::warning_level::ALLOW) {
        return;
    }
    borrow_check{*this}.run(body);
}

} // namespace ghoti::sema::analysis
