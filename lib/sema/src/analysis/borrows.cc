#include <algorithm>
#include <array>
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

#include "ast/expression.hh"
#include "ast/id.hh"
#include "markers.hh"
#include "module/sema/error.hh"
#include "races.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/conversions.hh"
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

// An element at an index known at compile time is `[3]`
[[nodiscard]] auto is_element(std::string_view step) noexcept -> bool {
    return step.starts_with('[');
}
// A part that a `@[disjoint]` call gave is `#call.slot`, with a `'` for one of an earlier turn
[[nodiscard]] auto is_part(std::string_view step) noexcept -> bool { return step.starts_with('#'); }

// What a parameter only holds a borrow of, by the slot that borrows it
[[nodiscard]] auto is_behind_slot(std::string_view step) -> bool { return step.starts_with('\''); }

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
    // What is lent, whose slots the place's are
    stdx::option<const types::type&>     type{};
    std::vector<stdx::option<kept_slot>> owned{};
    // Whether what is lent is what the value holds, by each name the value was reached under
    bool                    contents{false};
    std::vector<place_base> places{};
    // Whether that is just the memory one field owns, not whatever a call gave
    bool exact{false};
    // Whether it is memory taken from an allocator, whose own memory lies in `places`
    bool allocated{false};
    // The loans of the allocator it was taken from
    loan_set sources{};
    // Whether a loop may have made it again while an earlier one was still there
    bool many{false};
    // The loan this is only a part of, which a `@[disjoint]` call split
    stdx::option<u32> part_of{};
};

// What another thread was given, and where
struct lending {
    inst_id at;
    bool    may_write;

    [[nodiscard]] auto operator==(const lending&) const noexcept -> bool = default;
};

// The loan that another lasts as long as, and the call that made it
struct keeping {
    u32     by;
    inst_id at;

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
};

struct ending {
    ending_kind why;
    inst_id     at;

    [[nodiscard]] auto operator==(const ending&) const noexcept -> bool = default;
};

struct path_state {
    ankerl::unordered_dense::map<inst_id, slot_loans> held;
    ankerl::unordered_dense::map<u32, ending>         ended;
    // The loans that another thread may be using
    ankerl::unordered_dense::map<u32, lending> lent;
    // The loans a call gave away for as long as another one lasts
    ankerl::unordered_dense::map<u32, keeping> kept;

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
    for (const auto& [id, how] : b->lent) { a->lent.try_emplace(id, how); }
    for (const auto& [id, how] : b->kept) { a->kept.try_emplace(id, how); }
    return a;
}

// Forgets the endings of loans nothing holds any more, which another path may have made again
auto settle(flow_state& state, const slot_loans& yielded = {}) -> void {
    if (!state || state->ended.empty()) { return; }
    auto live{all_of(yielded)};
    for (const auto& [local, slots] : state->held) {
        for (const auto& slot : slots) { add_loans(live, slot); }
    }
    for (const auto& [id, how] : state->kept) { add_loans(live, {id, how.by}); }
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

// Walks a function's analyzed body in order, tracking which borrows each local may carry
class borrow_check {
  public:
    explicit borrow_check(analyzer& a) noexcept : a_{a}, mod_{a.mod()}, regions_{a.comp_} {}

    auto run(gsl::span<const inst_id> body) -> void {
        path_state in;
        receive(in);
        DISCARD(walk(body, std::move(in)));
        if (a_.fn_ && a_.fn_->is_literal && !a_.fn_->sealed) {
            a_.fn_->borrows.emplace(std::move(own_borrows_));
        }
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
    };

    struct walked {
        flow_state         state;
        slot_loans         yielded{};
        std::vector<shape> shapes{};
    };

    // A construct whose captures a `bind` inside it takes, and what each is taken from
    struct capture_source {
        std::vector<ref> from;
        bool             iterates{false};
        // What names the value each iterator's `next` gave
        std::vector<stdx::option<inst_id>> items{};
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
        sig_ = regions_.known_signature(*a_.fn_);
        if (!sig_) { return; }
        for (usize i{0}; i < sig_->params.size(); ++i) {
            const auto& param{sig_->params[i]};
            const auto  type{type_of(inst_ref(param.inst))};
            if (!type || slot_count(*type) != param.slots.size()) { continue; }
            params_.try_emplace(param.inst, i);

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
                    .made     = param.inst,
                    .of       = {.root    = param.inst,
                                 .path    = {behind},
                                 .slots   = std::move(reached),
                                 .foreign = foreign},
                    .through  = true,
                    .region   = param.regions[s],
                    .writable = may_write(*parts.back().first),
                    .origin   = param.slots[s].allocates ||
                                param.slots[s].what == comp::region_slot::kind::ORIGIN,
                    .type     = ref_to    ? stdx::option<const types::type&>{ref_to->underlying}
                                : view_of ? stdx::option<const types::type&>{view_of->underlying}
                                          : stdx::none,
                });
            }
        }
    }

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
            if (loans_[id].contents || std::ranges::binary_search(whole, id)) { continue; }
            auto lent{loans_[id].of};
            // A call may give a borrow of only a part of what it was lent
            const bool same{lays_out(loans_[id].type, reached)};
            // A trait object is all of the value it was made of, though not laid out as it
            lent.within = lent.within || (!same && reached.get_kind() != types::type_kind::DYN);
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
            p.bases.emplace_back(std::move(lent));
        }
        p.via.emplace_back(loans);
        p.through = true;
        p.payload.reset();
        p.type = &reached;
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
            if (!base.within) { places.emplace_back(base); }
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
        state_.ended.erase(known->second);
        return {known->second};
    }

    // Ends every borrow of what the value at `p` holds, but for those it lives by itself
    auto invalidate(inst_id at, const lent_place& p, ending_kind why, bool writes = true) -> void {
        if (p.raw || !may_own(*p.type)) { return; }
        auto mine{all_of(loans_at(p))};
        for (const auto& borrow : p.via) { add_loans(mine, borrow); }
        const auto end_contents{
            [&](gsl::span<const place_base> bases) { end_contents_of(at, bases, why, mine); }};
        ankerl::unordered_dense::set<u32> seen;
        end_contents(p.bases);
        if (!writes) { return check_marked(at, p, why); }
        // So is what it can write through the borrows it was made with, as a writer's buffer is
        std::vector<lent_place> pending{p};
        while (!pending.empty()) {
            const auto from{std::move(pending.back())};
            pending.pop_back();
            for (const auto id : written_through(from)) {
                if (loans_[id].contents || !seen.insert(id).second || !loans_[id].type) {
                    continue;
                }
                pending.emplace_back(
                    lent_place{.type = loans_[id].type.get(), .bases = {loans_[id].of}});
                end_contents(pending.back().bases);
            }
        }
        check_marked(at, p, why);
    }

    // The loans the value at `p` holds in a `&mut` or `[]mut` field of its own
    [[nodiscard]] auto written_through(const lent_place& p) -> loan_set {
        loan_set   out;
        const auto n{a_.comp_.nominal_of(*p.type)};
        if (!n) { return out; }
        const auto held{loans_at(p)};
        const auto terms{regions_.own_terms(*n)};
        for (usize i{0}; i < held.size() && i < terms.size(); ++i) {
            if (terms[i].what != comp::region_term::kind::DECLARED) { continue; }
            for (const auto id : held[i]) {
                if (loans_[id].writable) { add_loans(out, {id}); }
            }
        }
        return out;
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
                           if (base.within || base.root != place.root) { return false; }
                           return starts_with(place.path, base.path) ||
                                  (!l.exact && starts_with(base.path, place.path));
                       });
                   });
        });
    }

    // A function that ends borrows of what its own argument holds has to say so
    auto check_marked(inst_id at, const lent_place& p, ending_kind why) -> void {
        if (!sig_) { return; }
        for (const auto& base : p.bases) {
            const auto param{params_.find(base.root)};
            if (base.foreign || base.path.empty() || param == params_.end()) { continue; }
            const auto& given{sig_->params[param->second]};
            // One written through `&` has no way to say so
            const bool lent{given.type && !given.type->is_constant() &&
                            given.type->get_kind() == types::type_kind::REFERENCE};
            if (!lent || given.ends_contents || !unmarked_.insert(base.root).second) { continue; }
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
        return {{.title = fmt::format("Mark `{}` `@[invalidates]`",
                                      method ? mod_.string(mod_.decl_at(a_.fn_->decl).name)
                                             : a_.record(param).str_field()),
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
            if (auto base{place_of(indexed)}) {
                if (auto element{element_of(std::move(*base), index)}) { return element; }
            }
            break;
        }
        case tag::elem_val:
            if (auto base{place_of(mod_.data_of(*inst).bin.lhs)}) {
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
        const auto type{mod_.tag_of(root) == tag::param ? type_of(inst_ref(root))
                                                        : stdx::option<const types::type&>{}};
        if (!type) { return stdx::none; }
        return state_.held.emplace(root, slot_loans(slot_count(*type))).first->second;
    }

    [[nodiscard]] auto held_by(inst_id root) -> stdx::option<const slot_loans&> {
        if (const auto found{state_.held.find(root)}; found != state_.held.end()) {
            return found->second;
        }
        if (const auto found{made_.find(root)}; found != made_.end()) { return found->second; }
        if (mod_.tag_of(root) == tag::capture) { return receive_capture(root); }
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
                loans_.emplace_back<loan>(
                    {.made     = root,
                     .of       = {.root = root, .path = {THROUGH}, .slots = std::move(reached)},
                     .through  = true,
                     .writable = may_write(*parts.back().first),
                     .type     = types::pointee_of(*parts.back().first)});
            }
            held.emplace_back(loan_set{known->second});
        }
        return made_.insert_or_assign(root, std::move(held)).first->second;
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
        // A part of what a borrow reaches is lent as that part
        const bool narrow{own.path.size() > 1 ||
                          (!own.path.empty() && is_element(own.path.back()))};
        if (p.through && !p.payload && narrow) {
            for (const auto id : p.via.back()) {
                if (!loans_[id].contents) { add_loans(out, {narrowed(p, at, part, id)}); }
            }
            return out;
        }
        const bool captured{is_outer(own.root)};
        // A temporary lives as long as what it is lent to needs
        if ((!captured && !ends(own.root)) || (p.through && !p.payload)) { return out; }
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
        // Made again in a loop's next turn, it is a new one
        state_.ended.erase(known->second);
        add_loans(out, {known->second});
        return out;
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
                                       .part_of = whole});
        }
        return known->second;
    }

    // Whether `root` goes away while the function runs, as a local does and a kept temporary
    [[nodiscard]] auto ends(inst_id root) const -> bool {
        return is_local(mod_.tag_of(root)) || a_.temps_.contains(root);
    }

    auto end_loans(ending how, const auto& which) -> void {
        for (u32 id{0}; id < loans_.size(); ++id) {
            if (which(loans_[id])) { state_.ended.try_emplace(id, how); }
        }
        if (how.why == ending_kind::SCOPE) { return; }
        for (const auto& [id, keeper] : state_.kept) {
            if (state_.ended.contains(id) && !state_.ended.contains(keeper.by)) {
                report_kept(id, keeper);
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
        if (lent.region) { return !by.region || is_declared(*lent.region, *by.region); }
        // What isn't this body's own is its maker's to say
        if (lent.through) { return true; }
        if (by.region || by.through) { return false; }
        const auto mine{declared_at(lent.of.root)};
        const auto theirs{declared_at(by.of.root)};
        return mine && theirs && *mine <= *theirs;
    }

    auto report_kept(u32 id, const keeping& how) -> void {
        if (!reported_.insert(id).second) { return; }
        const auto&                  lent{loans_[id]};
        const auto&                  by{loans_[how.by]};
        const auto                   shown{[&](const loan& of) {
            const auto& places{of.contents && !of.places.empty() ? of.places.front() : of.of};
            return is_named(places.root) ? fmt::format("`{}`", name_at(places.root))
                                         : std::string{"a temporary"};
        }};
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
            fmt::format("This keeps a borrow of {} for as long as {} lasts, and {} may end first",
                        shown(lent),
                        by.region ? fmt::format("what {} borrows", shown(by)) : shown(by),
                        shown(lent)),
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
        for (const auto inst : body) { state_.held.erase(inst); }
    }

    // What `from` carries, laid out for a type with `count` slots
    [[nodiscard]] static auto adapt(slot_loans from, usize count) -> slot_loans {
        if (from.size() == count) { return from; }
        slot_loans out;
        out.assign(count, all_of(from));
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
            if (ended != state_.ended.end()) {
                report(id, at, ended->second);
            } else if (loans_[id].allocated && !state_.ended.empty()) {
                if (const auto source{ended_source(id)}) {
                    report(*source, at, state_.ended.find(*source)->second);
                }
            }
        }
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
    // Whether what is lent by `lent` may be reached at one of `bases`
    [[nodiscard]] static auto meets(const loan& lent, gsl::span<const place_base> bases) -> bool {
        return std::ranges::any_of(bases, [&](const place_base& base) {
            const auto shared{[&](const place_base& place) {
                return place.root == base.root && overlaps(place.path, base.path);
            }};
            return lent.contents ? std::ranges::any_of(lent.places, shared) : shared(lent.of);
        });
    }

    // Reads or writes the place at `bases`, which another thread may be using
    auto touch(inst_id at, gsl::span<const place_base> bases, bool writes) -> void {
        if (state_.lent.empty()) { return; }
        for (const auto& [id, how] : state_.lent) {
            if (!how.may_write && !writes) { continue; }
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
        for (usize i{0}; i < body.size(); ++i) {
            const auto inst{body[i]};
            const auto t{mod_.tag_of(inst)};
            if (t == tag::str) { continue; }
            if (t == tag::yield) {
                const auto given{mod_.data_of(inst).un.operand};
                auto       yielded{loans_of(given)};
                auto       shapes{std::vector{shape_of(given)}};
                end_scope(body);
                return {.state   = std::move(state_),
                        .yielded = std::move(yielded),
                        .shapes  = std::move(shapes)};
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
        made_.insert_or_assign(inst, type ? adapt_to(std::move(loans), *type) : loans);
    }
    auto hold(inst_id local, slot_loans loans) -> void {
        const auto type{type_of(inst_ref(local))};
        if (!type) { return; }
        state_.held.insert_or_assign(local, adapt_to(std::move(loans), *type));
    }

    // Whether anything goes on after `inst`
    [[nodiscard]] auto step(inst_id inst, tag t) -> bool {
        now_ = inst;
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
            touch(inst, *p, false);
            if (!dropped) { use(inst, loans); }
            made_.insert_or_assign(inst, loans);
            return true;
        }
        case tag::field_ptr:
        case tag::elem_ptr:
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
            if (!p || !type || type->get_kind() != types::type_kind::REFERENCE) { return true; }
            touch(inst, *p, !type->is_constant());
            auto made{borrowed(inst, *p)};
            if (type->is_constant()) { read_only(inst, made.front()); }
            make(inst, std::move(made));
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
            const auto outer{std::exchange(failing_, failure_tested(tested))};
            // `return .ok(x)` runs no `errdefer`
            const bool succeeds{failing_ && failing_ != outer && is_success(*failing_)};
            auto       taken{succeeds ? walked{} : walk(then_body, before)};
            failing_ = outer;
            auto other{walk(else_body, before)};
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
        case tag::drops:        drop(inst); return true;
        case tag::drop_temps:   drop_temps(inst); return true;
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
            leave(breaks_, *as_inst(d.bin.lhs), std::move(value), std::move(given));
            return false;
        }
        case tag::repeat: leave(repeats_, *as_inst(d.un.operand), {}, {}); return false;
        case tag::ret:
            // A failure carries nothing of what its `errdefer`s freed
            if (failing_ && as_inst(d.un.operand) == failing_) { return false; }
            return_loans(inst, returned(inst, d.un.operand));
            check_result(inst, d.un.operand);
            note_returned(inst, d.un.operand);
            return false;
        case tag::ret_residual: return_loans(inst, loans_of(d.un.operand)); return false;
        case tag::unreachable:  return false;
        case tag::loop:         return loop(inst);
        case tag::for_iter:     return for_loop(inst);
        case tag::match:        return match(inst);
        case tag::discard:      return true;
        case tag::builtin:
            // What a body gives comes from its frame, not from what it is resumed with
            if (static_cast<syntax::builtin_t>(a_.record(inst).u32_field()) ==
                syntax::builtin_t::RESUME) {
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
            check_result(inst, *a_.record(inst).ref_field());
        }
        // What a cancelled frame runs leaves the function, so nothing after sees it
        const bool leaves{t == tag::await_future || t == tag::gen_start || t == tag::gen_yield};
        // A future's body may have done it at any time until now
        if (t == tag::await_future) {
            for (const auto id : all_of(given)) {
                if (later_.contains(id)) { invalidate_lent(inst, id); }
            }
            end_lending(all_of(given));
        }
        flow_state out{state_};
        each_operand(
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> nested) {
                const auto before{state_};
                auto       ended{walk(nested, before).state};
                if (!leaves) { out = join(std::move(out), ended); }
                state_ = before;
            });
        state_ = std::move(*out);
        const auto type{type_of(inst_ref(inst))};
        if (t == tag::await_future && type) {
            const auto future{*a_.record(inst).ref_field()};
            if (const auto from{type_of(future)}) {
                made_.insert_or_assign(inst, output_of(whole.front().loans, *from, *type));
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
        if (const auto p{place_of(inst_ref(root))}) { read_dropped(at, *p, parts, path); }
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
        if (!st || drops.contains(p.type.get())) { return use(at, loans_at(p)); }
        for (const auto name : st->field_names) {
            path.emplace_back(name);
            if (const auto field{field_of(p, name)}) { read_dropped(at, *field, gone, path); }
            path.pop_back();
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
        flow_state out;
        slot_loans value;
        shape      given;
        for (auto& path : paths) {
            if (!path.state) { continue; }
            std::ranges::move(path.shapes, std::back_inserter(given.either));
            settle(path.state, path.yielded);
            out = join(std::move(out), path.state);
            if (value.size() < path.yielded.size()) { value.resize(path.yielded.size()); }
            for (usize i{0}; i < path.yielded.size(); ++i) { add_loans(value[i], path.yielded[i]); }
        }
        if (!out) { return false; }
        state_ = std::move(*out);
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
        return {.loans = loans_of(r), .closure = captures ? stdx::option<ref>{r} : stdx::none};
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
        merge(given.merged ? adapt(given.loans, out.size()) : adapt_to(given.loans, type));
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
                 .sources   = from});
            return {id};
        }
        add_loans(loans_[id].sources, from);
        auto& all{loans_[id].places};
        for (auto& place : places) {
            if (!std::ranges::contains(all, place)) { all.emplace_back(std::move(place)); }
        }
        // One that is still held is another turn's, and nothing tells the two apart
        const bool held{std::ranges::any_of(state_.held, [&](const auto& local) {
            return std::ranges::any_of(local.second, [&](const loan_set& slot) {
                return std::ranges::binary_search(slot, id);
            });
        })};
        loans_[id].many = loans_[id].many || (held && !state_.ended.contains(id));
        state_.ended.erase(id);
        return {id};
    }

    [[nodiscard]] static auto all_within(const shape& given) -> loan_set {
        auto out{all_of(given.loans)};
        for (const auto& [name, value] : given.fields) { add_loans(out, all_within(value)); }
        for (const auto& path : given.either) { add_loans(out, all_within(path)); }
        return out;
    }

    using pending = ankerl::unordered_dense::map<inst_id, walked>;

    auto leave(pending& jumps, inst_id target, slot_loans value, shape given) -> void {
        const auto to{std::ranges::find(targets_, target, &jump_target::inst)};
        const auto from{to == targets_.end() ? 0UZ : to->open};
        for (usize i{from}; i < open_.size(); ++i) { end_scope(open_[i]); }
        auto&      arrived{jumps[target]};
        flow_state from_here{std::move(state_)};
        settle(from_here, value);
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

    // The function's locals end as it returns, so nothing it gives may borrow from them
    // What `given` lends, and what turning it into the result's type does
    [[nodiscard]] auto returned(inst_id at, ref given) -> slot_loans {
        auto out{loans_of(given)};
        if (!a_.fn_->infers_return && !a_.fn_->generator) {
            if (auto erased{all_of(value_for(at, given, *a_.fn_->return_type))}; !erased.empty()) {
                out.emplace_back(std::move(erased));
            }
        }
        return out;
    }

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
            if (lent.region ? may_be_static(*lent.region) : lent.through) { continue; }
            if (!reported_.insert(id).second) { continue; }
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
            usize      slot{0};
            for (const auto digit : is_behind_slot(step) ? step.substr(1) : std::string_view{}) {
                slot = (slot * 10) + static_cast<usize>(digit - '0');
            }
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

    // Which of its parameters' borrows a function written in a body gives back
    auto note_returned(inst_id at, ref given) -> void {
        if (!sig_ || !a_.fn_->is_literal || a_.fn_->generator) { return; }
        const auto slots{value_for(at, given, *a_.fn_->return_type)};
        auto&      out{own_borrows_.returned};
        if (out.size() < slots.size()) { out.resize(slots.size()); }
        for (usize s{0}; s < slots.size(); ++s) {
            for (const auto id : slots[s]) {
                const auto& region{loans_[id].region};
                if (region && !std::ranges::contains(out[s], *region)) {
                    out[s].emplace_back(*region);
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
                }
            }
        }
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
            if (!a_.mutable_globals_.contains(base.root)) { continue; }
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
        use_way(at, *p);
        if (!declares) { touch(at, *p, true); }

        // Giving a union a new value leaves nothing for a borrow of its payload to see
        if (!p->raw) {
            end_loans({ending_kind::REPLACED, at}, [&](const loan& l) {
                return l.payload && std::ranges::any_of(p->bases, [&](const place_base& base) {
                           return base.root == l.of.root && base.path.size() <= *l.payload &&
                                  starts_with(l.of.path, base.path);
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
        keep_allocator(*p, loans);
        write(*p, loans);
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
        auto        p{place_of(from)};
        if (!p || !type) { return hold(inst, {}); }

        if (source.iterates) {
            // An item an iterator gives may borrow whatever the iterator does
            if (auto element{element_of(*p)}) {
                p = std::move(element);
            } else {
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
                    p->payload = p->bases.front().path.size();
                    for (auto& base : p->bases) { base.path.emplace_back(ELEMENT); }
                }
            }
        }
        if (!borrows(how)) { return hold(inst, loans_at(*p)); }
        const auto reached{types::pointee_of(*type)};
        auto       held{borrowed(inst, *p)};
        // Each turn's item is another one
        if (source.iterates && !held.front().empty()) {
            slot_loans item{std::move(held.front())};
            split(inst, item);
            held.front() = std::move(item.front());
        }
        // The payload's own slots come after the borrow of it
        auto inner{adapt({held.begin() + 1, held.end()}, reached ? slot_count(*reached) : 0)};
        inner.insert(inner.begin(), std::move(held.front()));
        hold(inst, std::move(inner));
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
        const bool typed{mod_.tag_of(init) == tag::array_lit};
        if (typed) { rec.skip_ref().skip_u32(); }
        if (typed || mod_.tag_of(init) == tag::init_array) {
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

    // The parts of a literal, each used where it is written
    [[nodiscard]] auto parts_of(inst_id init) -> shape {
        shape out;
        for (const auto& [name, value] : fields_given(init)) {
            DISCARD(use_value(init, value));
            out.fields.emplace_back(name, shape_of(value));
        }
        return out;
    }

    // What `r` carries once it is a `type`, which a `.{ ... }` with no type of its own becomes
    [[nodiscard]] auto value_for(inst_id at, ref r, const types::type& type) -> slot_loans {
        DISCARD(use_value(at, r));
        return laid_out(shape_of(r), type);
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
            return {.loans = use_value(call, r), .at = p};
        }
        // `p.method()` lends what the pointer points to
        if (index == 0 && p->type->get_kind() == types::type_kind::POINTER) { deref(*p); }
        touch(call, *p, !reads);
        auto loans{borrowed(call, *p, index)};
        if (reads) { read_only(call, loans.front()); }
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
        // A call leaving defaults off is one of the function its wrapper calls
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
        const auto sig{fn         ? regions_.known_signature(*fn)
                       : required ? stdx::option<const comp::signature_regions&>{*required}
                                  : stdx::none};

        std::vector<argument> args;
        const auto            receiver{a_.receiver_uses_.find(inst)};
        const bool            has_receiver{method && receiver != a_.receiver_uses_.end()};
        const auto            add_receiver{[&](ref object) {
            const auto how{receiver->second};
            args.emplace_back(argument_of(
                inst, object, 0, borrows(how), how == modifier::VALUE, how == modifier::REF));
        }};
        // `Clone.clone(x)` names the method's type, and lists its receiver first
        const bool listed{has_receiver && names_type(callee) && !written.empty()};
        if (has_receiver) {
            add_receiver(listed ? written.front() : callee);
        } else {
            use(inst, loans_of(callee));
        }
        usize position{listed ? 1UZ : 0UZ};
        for (const auto arg : gsl::span{written}.subspan(position)) {
            const bool lent{a_.borrowed_args_.contains(analyzer::borrowed_key(inst, arg))};
            const auto index{args.size()};
            const bool reads{sig && index < sig->params.size() &&
                             !sig->params[index].slots.empty() &&
                             !sig->params[index].slots.front().is_mutable};
            args.emplace_back(argument_of(inst, arg, static_cast<u32>(index), lent, false, reads));
            args.back().written = a_.arg_src(a_.src_of(inst), position++);
            // A literal is laid out as the type its parameter has, as what becomes a `dyn Fn` is
            const bool typed{sig && index < sig->params.size() && sig->params[index].type};
            if (typed && as_inst(arg) &&
                (shapes_.contains(*as_inst(arg)) || is_erased_fn(*sig->params[index].type))) {
                args.back().loans = laid_out(shape_of(arg), *sig->params[index].type);
            }
        }

        if (const auto type{type_of(callee)}) {
            run_closure(inst, *type, loans_of(callee));
            touch_captured(inst, *type, loans_of(callee));
        }
        for (const auto arg : written) {
            if (const auto type{type_of(arg)}) { run_closure(inst, *type, loans_of(arg)); }
        }
        if (fn && sig && !packed) { gather_packs(*fn, args); }
        // The receiver isn't among what is written
        const auto skipped{args.size() - std::min(args.size(), written.size())};
        // Defaults borrow nothing here
        if (sig && called && called.get() != target_of(inst)) {
            while (args.size() < sig->params.size()) { args.emplace_back(); }
        }
        if (sig && !packed && args.size() == sig->params.size()) {
            end_marked(inst, *sig, args, fn && fn->generator);
        }

        const auto own{as_inst(callee)};
        const bool bounded{a_.fn_ && own && mod_.tag_of(*own) == tag::param &&
                           mod_.tag_of(a_.fn_->func) == tag::func};
        const auto per_call{bounded ? regions_.lent_per_call(*a_.fn_, *own, true)
                                    : std::vector<usize>{}};
        const auto type{type_of(inst_ref(inst))};
        const auto count{type ? slot_count(*type) : 0};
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
            loan_set all{all_of(loans_of(callee))};
            for (usize i{0}; i < args.size(); ++i) {
                // Lent for this call alone, so only what it holds may come back
                const bool lent{std::ranges::contains(per_call, i)};
                for (usize s{lent ? 1UZ : 0UZ}; s < args[i].loans.size(); ++s) {
                    add_loans(all, args[i].loans[s]);
                }
            }
            if (type) {
                made_.insert_or_assign(inst, slot_loans(count, all));
            } else {
                make(inst, {all});
                shapes_.insert_or_assign(inst, shape{.loans = {all}, .merged = true});
            }
            return;
        }

        // What a closure captured may come back wherever its signature names no region
        const auto captured{fn && fn->env ? all_of(loans_of(callee)) : loan_set{}};
        const auto known{called ? borrows_known(*called) : stdx::none};
        if (fn) { note_given_functions(inst, *fn, *sig, written, skipped); }
        if (known) { keep_in_captures(inst, callee, *sig, *known, args); }
        auto result{passed_through(inst, *sig, args, captured, known, per_call)};
        keep_longer(inst, *sig, args);
        if (sig->is_disjoint) { split(inst, result); }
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
                if (loans_[id].contents || std::ranges::binary_search(whole, id)) { continue; }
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
            part.of.path.emplace_back(a_.comp_.lasting_name(
                fmt::format("#{}.{}{}", std::to_underlying(at), slot, earlier ? "'" : "")));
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
            for (usize s{0}; s < laid.size(); ++s) {
                const auto whole{split_in(laid[s])};
                const auto held{regions_.parts_holding(*param.type, s).back().first};
                for (const auto id : laid[s]) {
                    // An allocator says itself whether threads may share it
                    if (loans_[id].contents || loans_[id].origin ||
                        std::ranges::binary_search(whole, id)) {
                        continue;
                    }
                    const bool        writes{may_write(*held) && loans_[id].writable};
                    const std::vector bases{loans_[id].of};
                    touch(inst, bases, writes);
                    // One that only reads leaves a thread that writes as it is
                    const auto [known, fresh]{state_.lent.try_emplace(id, lending{inst, writes})};
                    if (!fresh && writes) { known->second = {inst, true}; }
                }
            }
        }
    }

    // A method that takes a handle has waited for it, unless it hands the loan on or bounds it
    auto take_back(const comp::signature_regions& sig, const argument& handle) -> void {
        if (state_.lent.empty() || sig.params.empty()) { return; }
        const auto& param{sig.params.front()};
        const auto  laid{lay_argument(handle.loans, param.regions.size())};
        loan_set    over;
        loan_set    kept;
        for (usize s{0}; s < param.regions.size(); ++s) {
            const auto region{param.regions[s]};
            if (param.slots[s].what != comp::region_slot::kind::DECLARED) { continue; }
            const bool handed_on{std::ranges::any_of(
                sig.result, [&](const auto& from) { return std::ranges::contains(from, region); })};
            add_loans(handed_on || !sig.outlives[region].empty() ? kept : over, laid[s]);
        }
        // One region may hold what another does too
        std::erase_if(over, [&](auto id) { return std::ranges::binary_search(kept, id); });
        end_lending(over);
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
            for (const auto id : lent_in(longer)) {
                for (const auto keeper : by) {
                    if (id == keeper || loans_[keeper].contents) { continue; }
                    const keeping how{keeper, at};
                    if (!lasts_as_long(loans_[id], loans_[keeper])) {
                        report_kept(id, how);
                    } else if (!loans_[id].region) {
                        state_.kept.try_emplace(id, how);
                    }
                }
            }
        }
    }

    auto end_lending(const loan_set& loans) -> void {
        for (const auto id : loans) {
            state_.lent.erase(id);
            // So are the parts of earlier turns, which a list of handles gives back as one
            std::erase_if(state_.lent, [&](const auto& entry) {
                const auto& lent{loans_[entry.first]};
                return lent.part_of && lent.part_of == loans_[id].part_of &&
                       lent.made == loans_[id].made;
            });
        }
    }

    // A call of a closure uses what it captured by reference
    auto touch_captured(inst_id at, const types::type& type, const slot_loans& loans) -> void {
        if (state_.lent.empty()) { return; }
        const auto  reached{types::pointee_of(type)};
        const auto& own{reached ? *reached : type};
        const auto  closure{own.get_data().as_opt<types::closure_t>()};
        if (!closure) { return; }
        usize first{reached ? 1UZ : 0UZ};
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
    [[nodiscard]] auto borrows_known(instance& fn) -> stdx::option<const literal_borrows&> {
        if (!fn.is_literal || fn.generator || !a_.comp_.settle_body(fn)) { return stdx::none; }
        return fn.borrows ? stdx::option<const literal_borrows&>{*fn.borrows} : stdx::none;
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
    // The same, when it is one written in a body
    [[nodiscard]] auto literal_at(ref r) const -> stdx::option<instance&> {
        const auto fn{function_at(r)};
        return fn && fn->is_literal ? fn : stdx::none;
    }

    // Leaves a function given for an `impl Fn<'s>(x: &'s T)` to be checked once its body is known
    auto note_given_functions(inst_id                        inst,
                              const instance&                fn,
                              const comp::signature_regions& sig,
                              gsl::span<const ref>           written,
                              usize                          skipped) -> void {
        for (usize i{0}; i < written.size() && i + skipped < sig.params.size(); ++i) {
            const auto given{literal_at(written[i])};
            if (!given) { continue; }
            const auto param{sig.params[i + skipped].inst};
            auto       lent{regions_.lent_per_call(fn, param, false)};
            if (lent.empty()) { continue; }
            regions_.check_later({
                .owner   = &a_.u_,
                .at      = a_.arg_src(a_.src_of(inst), i + skipped).value_or(a_.src_of(inst)),
                .given   = given.get(),
                .lent    = std::move(lent),
                .outside = regions_.lent_per_call(fn, param, true),
            });
        }
    }

    // What a call of a closure keeps of its arguments goes to what the closure captured
    auto keep_in_captures(inst_id                        inst,
                          ref                            callee,
                          const comp::signature_regions& sig,
                          const literal_borrows&         known,
                          const std::vector<argument>&   args) -> void {
        const auto type{type_of(callee)};
        if (!type || known.kept.empty()) { return; }
        const auto captures{captured_loans(*type, loans_of(callee))};
        for (const auto& [slot, region] : known.kept) {
            loan_set given;
            for (usize i{0}; i < args.size() && i < sig.params.size(); ++i) {
                const auto& param{sig.params[i]};
                const auto  laid{lay_argument(args[i].loans, param.regions.size())};
                for (usize s{0}; s < param.regions.size(); ++s) {
                    if (param.regions[s] == region) { add_loans(given, laid[s]); }
                }
            }
            const auto into{captures.find(slot)};
            if (into == captures.end()) { continue; }
            for (const auto id : into->second) {
                const auto lent{loans_[id]};
                if (lent.contents || !lent.type) { continue; }
                const lent_place p{
                    .type = lent.type.get(), .bases = {lent.of}, .through = lent.through};
                const slot_loans kept(slot_count(*p.type), given);
                check_kept(inst, p, kept);
                check_captured(inst, p, kept);
                keep(p, kept);
            }
        }
    }

    // The loans of each place a closure of `type` captured by reference, by capture slot
    [[nodiscard]] auto captured_loans(const types::type& type, const slot_loans& loans)
        -> ankerl::unordered_dense::map<u32, loan_set> {
        ankerl::unordered_dense::map<u32, loan_set> out;
        const auto                                  reached{types::pointee_of(type)};
        const auto&                                 own{reached ? *reached : type};
        const auto closure{own.get_data().as_opt<types::closure_t>()};
        const auto fn{closure ? a_.comp_.closure_body(own) : stdx::none};
        if (!fn || !fn->env) { return out; }
        usize first{reached ? 1UZ : 0UZ};
        for (u32 i{0}; i < closure->captures.size(); ++i) {
            const auto& capture{closure->captures[i]};
            const auto  slot{std::ranges::find(fn->env->fields, stdx::option<u32>{i})};
            if (capture.mode == types::capture_mode::MUT_REF && first < loans.size()) {
                out.emplace(static_cast<u32>(slot - fn->env->fields.begin()), loans[first]);
            }
            first += slot_count(*capture.storage_type);
        }
        return out;
    }

    // Ends what was borrowed from inside each argument the signature says a call may move
    auto end_marked(inst_id                        inst,
                    const comp::signature_regions& sig,
                    const std::vector<argument>&   args,
                    bool                           makes_future) -> void {
        for (usize i{0}; i < args.size(); ++i) {
            if (!sig.params[i].ends_contents) { continue; }
            if (sig.params[i].type && sig.params[i].type->get_kind() == types::type_kind::SLICE) {
                end_freed(inst, args[i]);
                continue;
            }
            if (!args[i].at) { continue; }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            invalidate(inst, p, ending_kind::INVALIDATED, sig.params[i].invalidates);
            if (makes_future && !args[i].loans.empty()) {
                for (const auto id : args[i].loans.front()) { later_.insert(id); }
            }
            // The call was given what it ends itself
            for (usize k{0}; k < args.size(); ++k) {
                if (k != i) { use(inst, args[k].loans); }
            }
        }
    }

    // Ends the memory a call was given to free, under each name it has
    auto end_freed(inst_id at, const argument& memory) -> void {
        if (memory.loans.empty()) { return; }
        const auto& freed{memory.loans.front()};
        for (const auto id : freed) {
            const auto& lent{loans_[id]};
            // What it was taken from is still there
            if (std::ranges::any_of(freed, [&](u32 other) {
                    return std::ranges::binary_search(loans_[other].sources, id);
                })) {
                continue;
            }
            const auto param{params_.find(lent.of.root)};
            const auto type{type_of(inst_ref(lent.of.root))};
            const bool given{lent.region && param != params_.end() && type &&
                             type->get_kind() == types::type_kind::SLICE};
            if ((!lent.allocated && !given) || lent.many || is_among_others(id)) { continue; }
            state_.ended.try_emplace(id, ending{ending_kind::FREED, at});
        }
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

    auto invalidate_lent(inst_id at, u32 id) -> void {
        const auto lent{loans_[id]};
        if (lent.contents || !lent.type) { return; }
        invalidate(at,
                   {.type = lent.type.get(), .bases = {lent.of}, .through = lent.through},
                   ending_kind::INVALIDATED);
    }

    // A closure's signature says nothing of its captures, so any call its body makes on one counts
    auto run_closure(inst_id at, const types::type& type, const slot_loans& loans) -> void {
        const auto  reached{types::pointee_of(type)};
        const auto& own{reached ? *reached : type};
        const auto  closure{own.get_data().as_opt<types::closure_t>()};
        const auto  fn{closure ? a_.comp_.closure_body(own) : stdx::none};
        if (!fn || !fn->env || fn->owner.get() != &a_.u_) { return; }
        const auto called{captures_called(fn->func)};
        for (const auto& [slot, lent] : captured_loans(type, loans)) {
            if (!called.contains(slot)) { continue; }
            for (const auto id : lent) { invalidate_lent(at, id); }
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
            const bool calls{t == tag::call || t == tag::field_call};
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

    // Whether the signature asks that what `region` borrows lives as long as the program
    [[nodiscard]] static auto lasts(const comp::signature_regions& sig, u32 region) -> bool {
        const auto end{std::ranges::find(
            sig.regions, comp::region_term::kind::STATIC, &comp::region_term::what)};
        return end != sig.regions.end() &&
               sig.flows(region, static_cast<u32>(end - sig.regions.begin()));
    }

    // What each slot of a call's result carries, once the arguments keep what `sig` says they do
    [[nodiscard]] auto passed_through(inst_id                              inst,
                                      const comp::signature_regions&       sig,
                                      const std::vector<argument>&         args,
                                      const loan_set&                      captured,
                                      stdx::option<const literal_borrows&> known = stdx::none,
                                      gsl::span<const usize> per_call = {}) -> slot_loans {
        std::vector<loan_set> by_region(sig.regions.size());
        // The memory taken from each allocator given, by its region
        std::vector<loan_set> taken(sig.regions.size());
        // What a borrow of an argument may give, which is something the argument holds
        std::vector<std::vector<std::pair<gsl::not_null<const types::type*>, loan_set>>> inside(
            sig.regions.size());
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig.params[i]};
            const auto  laid{param.type ? lay_argument(args[i].loans, *param.type)
                                        : lay_argument(args[i].loans, param.slots.size())};
            // Lent for this call alone, so nothing it gives or keeps borrows it
            const bool own{std::ranges::contains(per_call, i)};
            for (usize s{own ? 1UZ : 0UZ}; s < param.regions.size(); ++s) {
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
        }
        const auto reaching{[&](u32 wanted, const comp::region_slot& into) {
            loan_set out;
            for (u32 region{0}; region < by_region.size(); ++region) {
                if (!sig.flows(region, wanted)) { continue; }
                add_loans(out, by_region[region]);
                if (!into.allocates) { add_loans(out, taken[region]); }
            }
            return out;
        }};

        // What one argument lends may be kept by another the call can write to
        for (usize i{0}; i < args.size(); ++i) {
            const auto& param{sig.params[i]};
            if (!args[i].at || param.slots.size() < 2 || !is_writable(param)) { continue; }
            // Nothing is written to what a trait object holds
            if (param.slots[1].what == comp::region_slot::kind::OBJECT) { continue; }
            auto p{*args[i].at};
            if (p.type->get_kind() == types::type_kind::REFERENCE) { deref(p); }
            slot_loans kept;
            for (usize s{1}; s < param.regions.size(); ++s) {
                kept.emplace_back(reaching(param.regions[s], param.slots[s]));
                add_loans(kept.back(), held_inside(sig, inside, param.regions[s], stdx::none));
            }
            if (kept.size() != slot_count(*p.type)) { continue; }
            check_kept(inst, p, kept);
            check_captured(inst, p, kept);
            keep(p, kept);
        }

        slot_loans result;
        const auto given{type_of(inst_ref(inst))};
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
            for (const auto region : worked_out ? known->returned[s] : sig.result[s]) {
                add_loans(slot, reaching(region, sig.result_slots[s]));
                // An allocator borrows only where the one it stands for is
                if (sig.result_slots[s].allocates) {
                    for (const auto id : slot) {
                        if (loans_[id].made == inst) { loans_[id].origin = true; }
                    }
                    continue;
                }
                add_loans(slot, held_inside(sig, inside, region, to));
            }
            if (what == kind::UNWRITTEN || what == kind::LOST) { add_loans(slot, captured); }
        }
        return result;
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
    template <typename Inside>
    [[nodiscard]] static auto held_inside(const comp::signature_regions&   sig,
                                          const Inside&                    inside,
                                          u32                              region,
                                          stdx::option<const types::type&> same) -> loan_set {
        loan_set out;
        for (u32 from{0}; from < inside.size(); ++from) {
            if (!sig.flows(from, region)) { continue; }
            for (const auto& [type, loans] : inside[from]) {
                if (same && types::is_same_unqualified(*type, *same)) { continue; }
                add_loans(out, loans);
            }
        }
        return out;
    }

    // What the iterator at `p` gives through `next`, whose `Option` has the item's own slots
    [[nodiscard]] auto item_from(inst_id item, lent_place p) -> stdx::option<slot_loans> {
        const auto next{a_.callees_.find(item)};
        const auto sig{next == a_.callees_.end() ? stdx::none
                                                 : regions_.known_signature(*next->second)};
        if (!sig || sig->params.size() != 1) { return stdx::none; }
        std::vector<argument> args;
        if (p.type->get_kind() == types::type_kind::REFERENCE) {
            args.emplace_back<argument>({.loans = loans_at(p), .at = p});
        } else {
            args.emplace_back<argument>({.loans = borrowed(item, p), .at = p});
        }
        auto given{passed_through(item, *sig, args, {})};
        if (sig->is_disjoint) { split(item, given); }
        return given;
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
        const auto                         iterables{rec.refs_field()};
        const auto                         body{rec.body_field()};
        const auto                         else_body{rec.body_field()};
        const auto                         cursors{rec.body_field()};
        std::vector<stdx::option<inst_id>> items;
        for (usize taken{1}; const auto walked_over : iterables) {
            const auto range{as_inst(walked_over)};
            const bool named{(!range || mod_.tag_of(*range) != tag::range) &&
                             taken < cursors.size()};
            items.emplace_back(named ? stdx::option<inst_id>{cursors[taken]} : stdx::none);
            if (named) { taken += 2; }
        }
        slot_loans walked_loans;
        for (const auto walked_over : iterables) {
            std::ranges::move(use_value(inst, walked_over), std::back_inserter(walked_loans));
        }

        const flow_state in{std::move(state_)};
        flow_state       head{in};
        targets_.emplace_back<jump_target>({inst, open_.size()});
        captured_from_.emplace_back<capture_source>(
            {.from = {iterables.begin(), iterables.end()}, .iterates = true, .items = items});
        while (true) {
            auto last{join(walk(body, head).state, take(repeats_, inst).state)};
            // The next turn reads what it walks over again
            if (last) {
                state_ = std::move(*last);
                use(inst, walked_loans);
                last = std::move(state_);
            }
            settle(last, walked_loans);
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
            if (const auto p{place_of(subject)}) {
                use_way(inst, *p);
                touch(inst, *p, false);
            }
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
        for (const auto& capture : closure->captures) {
            const bool written{capture.mode == types::capture_mode::MUT_REF};
            if (!written && capture.mode != types::capture_mode::REF) { continue; }
            // A capturing generic is borrowed mutably only to be called, which a plain copy can be
            const bool keeps_writes{written && !capture.captured_type->is_generic_value()};
            const auto copy{fmt::format("{}{}", keeps_writes ? "mut " : "", capture.name)};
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
        return {
            {.title = fmt::format("Copy {} into the closure", names), .edits = std::move(edits)}};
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
                return fmt::format("This returns a borrow of {0}, which ends with the function; "
                                   "list {0} in the closure's capture clause to copy it",
                                   name);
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
            case ending_kind::FREED: return fmt::format("This uses {} after it was freed", name);
            case ending_kind::INVALIDATED:
            case ending_kind::OVERWRITTEN: break;
            }
            return std::string{};
        }()};
        std::vector<diagnostic_note> notes;
        notes.emplace_back(a_.comp_.located_note(
            a_.u_, mod_.src_of(lent.made), fmt::format("{} is borrowed here", name)));
        if (how && how->why != ending_kind::SCOPE && how->why != ending_kind::DROPPED) {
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
                               std::move(message),
                               std::move(notes),
                               temporary && how ? let_fixes(lent.of.root, how->at)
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

    auto report_contents(const loan& lent, inst_id at, const ending& how) -> void {
        if (how.why == ending_kind::FREED) {
            return a_.comp_.report_borrow(
                a_.u_,
                mod_.src_of(at),
                sema::error::BORROW_OUTLIVED,
                "This uses memory after it was freed",
                {a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is allocated here"),
                 a_.comp_.located_note(a_.u_, mod_.src_of(how.at), "and freed here")});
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
                if (step != THROUGH && !is_element(step) && !is_part(step)) {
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
            replaced
                ? fmt::format("This uses a borrow of what {} held, after it was given another "
                              "value, which dropped that",
                              shown)
                : fmt::format("This uses a borrow of what {} holds, after a call that may have "
                              "moved or released it; borrow it again after the call",
                              shown),
            {a_.comp_.located_note(a_.u_, mod_.src_of(lent.made), "It is borrowed here"),
             a_.comp_.located_note(a_.u_,
                                   mod_.src_of(how.at),
                                   replaced ? fmt::format("{} is given another value here", shown)
                                            : fmt::format("What {} holds may move here", shown))});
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
    // Parts of a loan's key: of memory the value owns, and of what a value holds
    static constexpr u32 OWN_PARTS{1U << 31U};
    static constexpr u32 CONTENTS{1U << 30U};
    static constexpr u32 ERASED_CLOSURE{1U << 29U};

  private:
    analyzer&          a_;
    const module_t&    mod_;
    comp::region_slots regions_;
    path_state         state_;
    std::vector<loan>  loans_;
    // The function's own signature, and which of its parameters each `param` is
    stdx::option<const comp::signature_regions&> sig_;
    ankerl::unordered_dense::map<inst_id, usize> params_;
    // Each loan by the instruction that lends, and which of its parts
    ankerl::unordered_dense::map<u64, u32> loan_ids_;
    // The value returned that is known to be a failure here
    stdx::option<inst_id> failing_;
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
    literal_borrows own_borrows_;
    // The first mention of each mutable global, by its symbol
    ankerl::unordered_dense::map<std::string_view, inst_id> globals_;
    // The first mention of each capture, by its slot
    ankerl::unordered_dense::map<u32, inst_id> captures_;
    // The parts `@[disjoint]` calls gave, by the call and its slot, then what each is part of
    ankerl::unordered_dense::map<std::pair<u64, u64>, u32> part_ids_;
    // Loans already said to be in use by another thread
    ankerl::unordered_dense::set<u32> reported_lent_;
    // Loans of what a future's body may move until it is awaited
    ankerl::unordered_dense::set<u32> later_;
};

auto analyzer::check_borrows(gsl::span<const inst_id> body, bool is_probe) -> void {
    PROFILE_FUNCTION();
    // A call that leaves defaults off is checked against the function itself
    if (fn_ && is_default_wrapper(*fn_)) { return; }
    borrow_check{*this}.run(body);
    if (!is_probe) { comp::races::note_body(*this); }
}

} // namespace ghoti::sema::analysis
