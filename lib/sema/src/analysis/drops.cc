#include "drops.hh"

#include <algorithm>
#include <array>
#include <charconv>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/statement.hh"
#include "conformance.hh"
#include "entry.hh"
#include "generics.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "match.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/held.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

using namespace uir;

namespace {

constexpr std::string_view DROP{"Drop"};
constexpr std::string_view DROP_METHOD{"drop"};
constexpr std::string_view DROP_FUNCTION{"__ghoti_drop"};
constexpr std::string_view DROP_REST_FUNCTION{"__ghoti_drop_rest"};

// Whether `t` may take a field it is given out of the local it is in
[[nodiscard]] constexpr auto may_take(tag t) noexcept -> bool {
    switch (t) {
    case tag::move:
    case tag::await_future:
    case tag::ret:
    case tag::ret_value:
    case tag::break_to:
    case tag::yield:
    case tag::drops:
    case tag::let_value:
    case tag::store:
    case tag::call:
    case tag::field_call:
    case tag::closure:
    case tag::unwrap:
    case tag::gen_yield:
    case tag::init_struct:
    case tag::init_array:
    case tag::with_init:
    case tag::array_lit:    return true;
    default:                return false;
    }
}

// Whether `t` takes a value it is given as it runs, with nothing in between to leave by
[[nodiscard]] constexpr auto takes_at_once(tag t) noexcept -> bool {
    switch (t) {
    case tag::store:
    case tag::let_value:
    case tag::ret:
    case tag::ret_value:
    case tag::break_to:
    case tag::init_struct:
    case tag::init_array:
    case tag::with_init:
    case tag::array_lit:
    case tag::unwrap:
    case tag::call:
    case tag::field_call:
    case tag::closure:
    case tag::await_future:
    case tag::gen_yield:    return true;
    default:                return false;
    }
}

// Whether code of `t` may leave the function, or the loop around it, before it ends
[[nodiscard]] constexpr auto may_leave(tag t) noexcept -> bool {
    switch (t) {
    case tag::unwrap:
    case tag::await_future:
    case tag::gen_yield:
    case tag::condbr:
    case tag::unwrap_branch:
    case tag::match:
    case tag::block:
    case tag::loop:
    case tag::for_iter:
    case tag::bool_and:
    case tag::bool_or:       return true;
    default:                 return false;
    }
}

// Whether `t` makes a value of its own, rather than naming one that lives somewhere
[[nodiscard]] constexpr auto makes_value(tag t) noexcept -> bool {
    switch (t) {
    case tag::call:
    case tag::field_call:
    case tag::init_struct:
    case tag::init_array:
    case tag::with_init:
    case tag::array_lit:
    case tag::unwrap:
    case tag::unwrap_branch:
    case tag::await_future:
    case tag::move:
    case tag::match:
    case tag::condbr:
    case tag::block:
    case tag::loop:
    case tag::for_iter:
    case tag::builtin:
    case tag::closure:       return true;
    default:                 return false;
    }
}

} // namespace

auto drops::needed(types::type& type) -> result<bool> { return comp::drops{a_.comp_}.needed(type); }

auto drops::analyze_drops(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto carried{rec.ref_field()};
    const auto locals{rec.refs_field()};
    if (a_.comp_.checking_bounds() || a_.typing_) { return a_.void_value(); }
    TRY(a_.read_result(inst));

    std::vector<ref> dropped;
    for (const auto local : locals) {
        // One that failed to be made, or that only names a constant, has nothing to drop
        const auto held{a_.values_.find(*as_inst(local))};
        if (held == a_.values_.end()) { continue; }
        const auto& value{held->second};
        if (const auto pack{value.as_opt<pack_ref>()}) {
            for (const auto& element : a_.packs_[pack->index]) {
                auto& type{a_.type_of(element)};
                if (!element.is<slot_value>() && !element.is<comptime_place>()) { continue; }
                if (types::pointee_of(type) || !TRY(needed(type))) { continue; }
                dropped.emplace_back(local);
                break;
            }
            continue;
        }
        const bool stored{value.is<gir::value>() || value.is<slot_value>() || value.is<place>() ||
                          value.is<comptime_place>() || value.is<ip::index>() ||
                          value.is<global_const>()};
        const auto known{a_.comptime_value(value)};
        if (!stored || (known && a_.comp_.constants().is_type(*known))) { continue; }
        auto& type{a_.type_of(value)};
        if (type.is_poison() || !TRY(needed(type))) { continue; }
        // A capture is given its value rather than analyzed, so its type in this turn is noted here
        if (!a_.unrolling_.empty()) {
            a_.unrolled_owners_.insert_or_assign(*as_inst(local), &type);
        }
        dropped.emplace_back(local);
    }
    if (dropped.empty()) { return a_.void_value(); }

    if (a_.is_comptime()) {
        if (carried) { TRY(keep_known(*carried)); }
        for (const auto local : dropped) {
            // What left with the exit is a plain value now, not memory of the scope's
            const auto held{a_.values_.find(*as_inst(local))};
            if (held == a_.values_.end()) { continue; }
            if (const auto pack{held->second.as_opt<pack_ref>()}) {
                if (a_.taken_packs_.contains(pack->index)) { continue; }
                const auto elements{a_.packs_[pack->index]};
                for (const auto& element : elements) {
                    if (const auto at{element.as_opt<comptime_place>()}) {
                        TRY(drop_known(*at, {}, a_.src_of(inst)));
                    }
                }
                continue;
            }
            if (const auto known{held->second.as_opt<comptime_place>()}) {
                const auto at{*known};
                // A type's own method releases the `self` it is given
                if (releases_itself(*as_inst(local))) { settle_known(at); }
                TRY(drop_known(at, {}, a_.src_of(inst), *as_inst(local)));
            }
        }
        return a_.void_value();
    }
    if (carried) { TRY(settle_carried(std::array{*carried})); }
    for (const auto local : dropped) { TRY(drop_local(inst, local)); }
    return a_.void_value();
}

auto drops::settle_carried(gsl::span<const ref> carried) -> result<void> {
    std::vector<ref>                      pending{carried.begin(), carried.end()};
    ankerl::unordered_dense::set<inst_id> seen;
    while (!pending.empty()) {
        const auto inst{as_inst(pending.back())};
        pending.pop_back();
        if (!inst || !seen.insert(*inst).second) { continue; }
        const auto held{a_.values_.find(*inst)};
        if (held == a_.values_.end()) { continue; }

        // An untyped literal is built where it is given a type, from parts read now
        if (held->second.is<anon_init>()) {
            uir::each_operand(
                a_.mod(),
                held->second.as<anon_init>().inst,
                [&](ref part) { pending.emplace_back(part); },
                [](auto) {});
            continue;
        }
        const auto t{a_.mod().tag_of(*inst)};
        const bool aliases{t == tag::field_val || t == tag::elem_val || t == tag::deref};
        if (const auto slot{held->second.as_opt<slot_value>()}; slot && aliases && !slot->known) {
            const auto src{a_.src_of(*inst)};
            auto&      type{*slot->type};
            const auto read{TRY(a_.as_runtime(operand{*slot}, src))};
            const auto kept{a_.spill(read, type, false)};
            a_.values_.insert_or_assign(*inst, slot_value{.address = kept.address, .type = &type});
        }
    }
    return {};
}

auto drops::storage_of(inst_id local) -> stdx::option<place> {
    const auto held{a_.values_.find(local)};
    if (held == a_.values_.end()) { return stdx::none; }
    if (const auto slot{held->second.as_opt<place>()}) {
        if (!slot->pending && !slot->address.type) { return stdx::none; }
        return slot->pending ? a_.settle(*slot) : *slot;
    }
    if (const auto slot{held->second.as_opt<slot_value>()}) {
        return place{.address = slot->address, .pointee = slot->type, .is_mutable = true};
    }
    return stdx::none;
}

auto drops::drop_local(inst_id inst, ref local) -> result<void> {
    const auto& src{a_.src_of(inst)};
    const auto  binding{*as_inst(local)};
    if (const auto held{a_.values_.find(binding)};
        held != a_.values_.end() && held->second.is<pack_ref>()) {
        const auto elements{a_.packs_[held->second.as<pack_ref>().index]};
        for (const auto& element : elements) {
            const auto at{element.as_opt<slot_value>()};
            if (!at || types::pointee_of(*at->type) || !TRY(needed(*at->type))) { continue; }
            TRY(emit_guarded(place{.address = at->address, .pointee = at->type, .is_mutable = true},
                             {.at = inst, .local = binding, .type = at->type},
                             src));
        }
        return {};
    }
    auto slot{storage_of(binding)};
    if (!slot) {
        const auto held{a_.values_.at(binding)};
        auto&      type{a_.type_of(held)};
        const auto value{TRY(a_.as_runtime(held, src))};
        slot.emplace(a_.spill(value, type, false));
    }
    // A destructuring takes its hidden local apart, variants included, as soon as it is made
    if (is_taken_apart(binding)) {
        using state = drop_site::state;
        std::vector<analyzer::part_path> taken;
        if (const auto known{taken_parts().find(binding)}; known != taken_parts().end()) {
            std::ranges::copy_if(known->second, std::back_inserter(taken), [&](const auto& path) {
                return part_drops(*slot->pointee, path);
            });
        }
        TRY(emit_guarded(*slot,
                         {.at     = inst,
                          .local  = binding,
                          .type   = slot->pointee,
                          .when   = state::WHOLE,
                          .let_go = left_apart(*slot->pointee, taken, false)},
                         src));
        const auto after{open_guard({.at     = inst,
                                     .local  = binding,
                                     .type   = slot->pointee,
                                     .when   = state::APART,
                                     .let_go = left_apart(*slot->pointee, taken, true)})};
        TRY(drop_rest(*slot, std::move(taken), src));
        close_guard(after);
        return {};
    }
    return drop_part(*slot, {.at = inst, .local = binding, .type = slot->pointee}, src);
}

auto drops::is_taken_apart(inst_id local) const -> bool {
    return a_.mod().tag_of(local) == tag::let_value &&
           a_.record(local).str_field().starts_with(ast::DESTRUCTURED_PREFIX);
}

auto drops::step_into(inst_id part) const -> stdx::option<part_step> {
    const auto& m{a_.mod()};
    const auto  t{m.tag_of(part)};
    if (t == tag::field_ptr || t == tag::field_val) {
        auto       rec{a_.record(part)};
        const auto object{*rec.ref_field()};
        return part_step{.object = object, .name = rec.str_field()};
    }
    if (t != tag::elem_ptr && t != tag::elem_val) { return stdx::none; }

    // An element is named by its index, read off the literal as it may not be analyzed yet
    const auto& d{m.data_of(part)};
    ref         object{d.bin.lhs};
    ref         index{d.bin.rhs};
    if (t == tag::elem_ptr) {
        auto rec{a_.record(part)};
        object = *rec.ref_field();
        index  = *rec.ref_field();
    }
    const auto at{as_inst(index)};
    const auto type{a_.type_held(object)};
    if (!at || m.tag_of(*at) != tag::int_value || (type && types::pointee_of(*type))) {
        return stdx::none;
    }
    return part_step{
        .object = object,
        .name   = a_.comp_.lasting_name(fmt::format("{}", m.data_of(*at).int_value)),
    };
}

auto drops::part_drops(const types::type& type, const analyzer::part_path& path) const -> bool {
    gsl::not_null<const types::type*> at{&type};
    for (const auto name : path) {
        if (const auto arr{at->get_data().as_opt<types::array>()}) {
            at = &arr->underlying;
            continue;
        }
        const auto st{at->get_data().as_opt<types::struct_t>()};
        const auto un{at->get_data().as_opt<types::union_t>()};
        if (!st && !un) { return false; }
        const auto index{index_of(st ? st->field_names : un->field_names, name)};
        const auto field{index ? (st ? st->fields : un->fields)[*index]
                               : stdx::option<types::type&>{}};
        if (!field) { return false; }
        at = field.raw();
    }
    return types::needs_drop(a_.comp_.ctx().drop_types, *at);
}

auto drops::part_of(ref named) const -> std::pair<stdx::option<inst_id>, analyzer::part_path> {
    analyzer::part_path path;
    const auto&         m{a_.mod()};
    auto                at{as_inst(named)};
    if (at && m.tag_of(*at) == tag::load) { at = as_inst(m.data_of(*at).un.operand); }
    for (auto step{at ? step_into(*at) : stdx::none}; step;
         step = at ? step_into(*at) : stdx::none) {
        at = as_inst(step->object);
        path.emplace_back(step->name);
    }
    std::ranges::reverse(path);
    return {at, std::move(path)};
}

auto drops::drop_part(const place& slot, drop_site site, const source& src) -> result<void> {
    // Something inside was moved out somewhere, so each part has a branch of its own
    const auto [owner, within]{
        site.written ? part_of(*site.written)
                     : std::pair{stdx::option<inst_id>{site.local}, analyzer::part_path{}}};
    auto at{within};
    at.insert(at.end(), site.path.begin(), site.path.end());
    const auto& parts{taken_parts()};
    const auto  taken{owner ? parts.find(*owner) : parts.end()};
    const bool  splits{taken != parts.end() &&
                       std::ranges::any_of(taken->second, [&](const auto& path) {
                          return path.size() > at.size() &&
                                 std::ranges::equal(gsl::span{path}.first(at.size()), at) &&
                                 drops_field(*slot.pointee, path[at.size()]);
                       })};
    const auto  st{slot.pointee->get_data().as_opt<types::struct_t>()};
    if (splits && st) {
        const auto fields{std::vector(st->fields.begin(), st->fields.end())};
        const auto names{std::vector(st->field_names.begin(), st->field_names.end())};
        for (usize i{0}; i < fields.size(); ++i) {
            if (!fields[i] || !TRY(needed(*fields[i]))) { continue; }
            auto part{site};
            part.path.emplace_back(names[i]);
            part.type = fields[i].raw();
            TRY(drop_part(TRY(a_.field_place(slot, names[i], src)), std::move(part), src));
        }
        return {};
    }

    return emit_guarded(slot, std::move(site), src);
}

auto drops::emit_guarded(const place& slot, drop_site site, const source& src) -> result<void> {
    const auto given{a_.given_items_.find(site.local)};
    const auto first{given == a_.given_items_.end() ? stdx::none
                                                    : stdx::option<gir::value>{given->second}};
    const auto after{open_guard(std::move(site))};
    {
        const auto branch{a_.runtime_branch()};
        TRY(first ? drop_items_from(slot, *first, src) : call_drop(slot, src));
    }
    close_guard(after);
    return {};
}

auto drops::open_guard(drop_site site) -> gir::segment_id {
    const auto dropping{a_.new_segment()};
    const auto after{a_.new_segment()};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto always{a_.constant(a_.comp_.constants().intern(true, bool_type), bool_type)};
    site.segment.emplace(*a_.builder_.get_segment());
    site.branch.emplace(a_.builder_.emit_cond_goto(always, dropping, after));
    a_.drop_sites_.emplace_back(std::move(site));
    a_.switch_to(dropping);
    return after;
}

auto drops::close_guard(gir::segment_id after) -> void {
    if (!a_.terminated()) { a_.emit_goto(after); }
    a_.switch_to(after);
}

auto drops::call_drop(const place& slot, const source& src) -> result<void> {
    const auto decl{TRY(a_.comp_.prelude_decl(DROP_FUNCTION, a_.u_, src))};
    const auto generic{decl.as_opt<generic_ref>()};
    ASSERT(generic, "the function that drops a value is generic over its type");
    a_.comp_.note_drop_function(*generic->fn);
    auto&            type{*a_.comp_.ctx().pool.value_type(*slot.pointee)};
    auto&            by_ref{a_.comp_.ctx().get_reference(types::mut::MUTABLE, type)};
    const gir::value self{a_.builder_.emit_address_of(slot.address, by_ref), by_ref};
    TRY(a_.call_generic(*generic->fn, {call_arg{.value = operand{self}}}, src, src));
    return {};
}

auto drops::drop_items_from(const place& slot, gir::value first, const source& src)
    -> result<void> {
    // Noted for its body, which the other calls
    const auto each{TRY(a_.comp_.prelude_decl(DROP_FUNCTION, a_.u_, src))};
    a_.comp_.note_drop_function(*each.as<generic_ref>().fn);
    const auto decl{TRY(a_.comp_.prelude_decl(DROP_REST_FUNCTION, a_.u_, src))};
    const auto generic{decl.as_opt<generic_ref>()};
    ASSERT(generic, "the function that drops the rest of an array is generic over its type");
    auto&            type{*a_.comp_.ctx().pool.value_type(*slot.pointee)};
    auto&            by_ref{a_.comp_.ctx().get_reference(types::mut::MUTABLE, type)};
    auto&            usize_type{a_.builtin(types::type_kind::USIZE)};
    const gir::value self{a_.builder_.emit_address_of(slot.address, by_ref), by_ref};
    const gir::value from{a_.builder_.emit_load(first, usize_type), usize_type};
    TRY(a_.call_generic(*generic->fn,
                        {call_arg{.value = operand{self}}, call_arg{.value = operand{from}}},
                        src,
                        src));
    return {};
}

auto drops::gives_items(ref iterable, const types::type& item) const -> bool {
    const auto made{as_inst(iterable)};
    return made && a_.temps_.contains(*made) && types::needs_drop(a_.comp_.ctx().drop_types, item);
}

auto drops::give_known_item(ref iterable, const types::type& item, usize at) -> result<void> {
    if (!gives_items(iterable, item)) { return {}; }
    const auto held{a_.values_.find(*as_inst(iterable))};
    if (held == a_.values_.end() || !held->second.is<comptime_place>()) { return {}; }
    auto       place{held->second.as<comptime_place>()};
    const auto array{a_.type_of(operand{place}).get_data().as_opt<types::array>()};
    if (!array) { return {}; }
    place.path.emplace_back(comptime_step{static_cast<u32>(at), &array->underlying});
    return vacate(place, a_.src_of(*as_inst(iterable)));
}

auto drops::names_type(inst_id inst) const -> bool {
    const auto held{a_.values_.find(inst)};
    const auto known{held == a_.values_.end() ? stdx::none : a_.comptime_value(held->second)};
    return known && a_.comp_.constants().is_type(*known);
}

auto drops::takes(inst_id inst, ref r) const -> bool {
    const auto made{a_.type_owned(inst_ref(inst))};
    const auto how{a_.receiver_uses_.find(inst)};
    const bool by_value{how != a_.receiver_uses_.end() &&
                        how->second == ast::type_modifier::modifier::VALUE};
    const auto t{a_.mod().tag_of(inst)};
    const auto lent{[&] { return a_.borrowed_args_.contains(analyzer::borrowed_key(inst, r)); }};
    switch (t) {
    // The left side is where the value goes
    case tag::break_to:
    case tag::store:        return a_.mod().data_of(inst).bin.rhs == r;
    case tag::let_value:
    case tag::ret:
    case tag::ret_value:
    case tag::yield:
    case tag::gen_yield:
    case tag::init_struct:
    case tag::init_array:
    case tag::with_init:
    case tag::array_lit:
    case tag::await_future:
    case tag::closure:      return true;
    // One that gives a plain copy leaves the rest to be dropped
    case tag::unwrap:
        return !made || types::needs_drop(a_.comp_.ctx().drop_types, *made) ||
               a_.residuals_taken_.contains(inst);
    case tag::call:       return *a_.record(inst).ref_field() != r && !lent();
    case tag::field_call: return *a_.record(inst).ref_field() == r ? by_value : !lent();
    // A builtin gives back what it was given, or only looks at it, as `@TypeOf` does
    case tag::builtin:
        return (made && !names_type(inst) && types::needs_drop(a_.comp_.ctx().drop_types, *made));
    default: return false;
    }
}

auto drops::own_known(const operand& value) -> result<operand> {
    const auto known{a_.comptime_value(value)};
    if (!known || a_.comp_.constants().is_type(*known)) { return value; }
    auto& type{a_.type_of(value)};
    if (types::pointee_of(type) || !TRY(needed(type))) { return value; }
    auto kept{a_.comp_.new_alloc({.type                = type,
                                  .contents            = {.whole = *known, .parts = {}},
                                  .frame               = a_.frame_,
                                  .runtime_depth       = a_.absolute_runtime_depth(),
                                  .keeps_comptime_type = false})};
    kept.read_only = true;
    return operand{std::move(kept)};
}

auto drops::own_captures(gsl::span<const inst_id> pattern) -> result<void> {
    for (const auto inst : pattern) {
        if (a_.mod().tag_of(inst) != tag::bind) { continue; }
        const auto held{a_.values_.find(inst)};
        if (held != a_.values_.end()) { held->second = TRY(own_known(held->second)); }
    }
    return {};
}

auto drops::take_apart_known(inst_id let) -> result<void> {
    stdx::option<ref> init;
    if (a_.mod().tag_of(let) == tag::store) {
        init = a_.mod().data_of(let).bin.rhs;
    } else {
        auto rec{a_.record(let)};
        init = rec.skip_str().skip_ref().ref_field();
    }
    const auto root{init ? root_of(*init) : stdx::none};
    if (!root || *root == let || !is_taken_apart(*root)) { return {}; }
    return keep_known(*init);
}

auto drops::root_of(ref part) const -> stdx::option<inst_id> {
    const auto& m{a_.mod()};
    auto        at{as_inst(part)};
    while (at) {
        const auto t{m.tag_of(*at)};
        if (t == tag::load) {
            at = as_inst(m.data_of(*at).un.operand);
        } else if (const auto step{step_into(*at)}) {
            at = as_inst(step->object);
        } else {
            break;
        }
    }
    return at;
}

auto drops::vacate(const comptime_place& at, const source& src) -> result<void> {
    auto&      type{a_.type_of(operand{at})};
    const auto gone{a_.comp_.constants().intern(ip::undefined_value{}, type)};
    auto&      alloc{a_.comp_.alloc_at(at)};
    if (at.path.empty()) {
        alloc.contents = comptime_contents{.whole = gone, .parts = {}};
        return {};
    }
    return a_.store_contents(alloc.contents, *alloc.type, at.path, gone, src);
}

auto drops::only_asks() const -> bool { return a_.typing_ || a_.unevaluated_; }

auto drops::leave_known(ref named) -> result<void> {
    if (only_asks()) { return {}; }
    const auto inst{as_inst(named)};
    const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
    if (held == a_.values_.end()) { return {}; }
    const auto at{held->second.as_opt<comptime_place>()};
    if (!at || !TRY(needed(a_.type_of(held->second)))) { return {}; }
    return vacate(*at, a_.src_of(*inst));
}

auto drops::keep_known(ref value) -> result<void> {
    if (a_.comp_.ctx().drop_types.empty() || only_asks()) { return {}; }
    const auto&                           m{a_.mod()};
    std::vector<ref>                      pending{value};
    ankerl::unordered_dense::set<inst_id> seen;
    while (!pending.empty()) {
        const auto next{as_inst(pending.back())};
        pending.pop_back();
        if (!next || !seen.insert(*next).second) { continue; }
        const auto held{a_.values_.find(*next)};
        if (held == a_.values_.end() || names_type(*next)) { continue; }
        // A tuple of a pack is built once it is given a type, after the pack's scope has ended
        if (const auto pack{held->second.as_opt<pack_ref>()}) {
            a_.taken_packs_.insert(pack->index);
            continue;
        }
        const auto t{m.tag_of(*next)};
        const bool names{t == tag::let_value || t == tag::param || t == tag::bind};
        const bool reads{t == tag::load || step_into(*next)};
        if (names || reads) {
            // What leaves is read now, and its place holds nothing the scope could still drop
            const auto root{root_of(inst_ref(*next))};
            const auto from{root ? a_.values_.find(*root) : a_.values_.end()};
            auto&      type{a_.type_of(held->second)};
            const bool leaves{from != a_.values_.end() && from->second.is<comptime_place>() &&
                              !types::pointee_of(type) && TRY(needed(type))};
            if (const auto at{held->second.as_opt<comptime_place>()}) {
                const auto read{a_.load_comptime(*at)};
                if (leaves) { TRY(vacate(*at, a_.src_of(*next))); }
                a_.values_.insert_or_assign(*next, read);
            } else if (leaves) {
                auto                          place{from->second.as<comptime_place>()};
                std::vector<std::string_view> path;
                for (auto part{*next}; part != *root;) {
                    if (m.tag_of(part) == tag::load) {
                        part = *as_inst(m.data_of(part).un.operand);
                        continue;
                    }
                    const auto step{*step_into(part)};
                    part = *as_inst(step.object);
                    path.emplace_back(step.name);
                }
                const auto& src{a_.src_of(*next)};
                for (const auto name : path | std::views::reverse) {
                    auto&      whole{a_.type_of(operand{place})};
                    const auto arr{whole.get_data().as_opt<types::array>()};
                    if (arr) {
                        u32 index{0};
                        std::from_chars(name.data(), name.data() + name.size(), index);
                        place.path.emplace_back(comptime_step{index, &arr->underlying});
                        continue;
                    }
                    const auto inner{TRY(a_.comptime_field_place(place, name, src))};
                    place = inner.as<comptime_place>();
                }
                TRY(vacate(place, src));
            }
            continue;
        }
        // What a value is built from leaves with it, as far as it was handed over
        if (!makes_value(t) || t == tag::match || t == tag::condbr || t == tag::unwrap_branch ||
            t == tag::block || t == tag::loop || t == tag::for_iter || t == tag::closure) {
            continue;
        }
        uir::each_operand(
            m,
            *next,
            [&](ref r) {
                if (passes_on(*next) || takes(*next, r)) { pending.emplace_back(r); }
            },
            [](auto) {});
    }
    return {};
}

auto drops::take_known(inst_id inst, bool called) -> result<void> {
    const auto t{a_.mod().tag_of(inst)};
    // What a call or a builtin does with a value is known once it is analyzed
    const bool waits{t == tag::call || t == tag::field_call || t == tag::builtin ||
                     t == tag::unwrap};
    if (waits != called) { return {}; }
    // Most code has nothing it could take: no temporary made so far, and no local it leaves empty
    const bool in_prelude{a_.comp_.is_prelude_source(a_.u_)};
    const bool made{!a_.temps_.empty() ||
                    std::ranges::any_of(a_.temp_scopes_,
                                        [](const auto& scope) { return !scope.made.empty(); })};
    if (!made && !in_prelude && t != tag::field_call) { return {}; }

    std::vector<ref> given;
    uir::each_operand(
        a_.mod(),
        inst,
        [&](ref r) {
            if (takes(inst, r)) { given.emplace_back(r); }
        },
        [](auto) {});
    if (given.empty() || passes_on(inst)) { return {}; }
    // A method that takes `self` takes the local it is called on
    if (t == tag::field_call && std::ranges::contains(given, *a_.record(inst).ref_field())) {
        TRY(leave_known(*a_.record(inst).ref_field()));
    }
    // The prelude hands values on without writing `move`
    if (in_prelude) {
        for (const auto r : given) { TRY(keep_known(r)); }
    }
    if (!made) { return {}; }
    for (const auto part : parts_of(given)) {
        for (auto& scope : a_.temp_scopes_) { std::erase(scope.made, part); }
        // A temporary taken is a plain value again
        const auto held{a_.values_.find(part)};
        if (held == a_.values_.end() || !a_.temps_.contains(part)) { continue; }
        if (const auto at{held->second.as_opt<comptime_place>()}) {
            const auto read{a_.load_comptime(*at)};
            a_.values_.insert_or_assign(part, read);
        }
    }
    return {};
}

auto drops::replace_known(inst_id inst, const comptime_place& at, const operand& value)
    -> result<void> {
    if (a_.comp_.ctx().drop_types.empty()) { return {}; }
    const auto lhs{a_.mod().data_of(inst).bin.lhs};
    if (through_raw(lhs)) { return {}; }
    const auto known{a_.comptime_value(value)};
    const bool undefined{known && known_is<ip::undefined_value>(a_.comp_.constants(), *known)};
    if (undefined && a_.comp_.is_prelude_source(a_.u_)) { return {}; }
    const auto& alloc{a_.comp_.alloc_at(at)};
    if (!alloc.type) { return {}; }

    const auto& src{a_.src_of(inst)};
    if (!at.path.empty()) {
        auto parent{at};
        parent.path.pop_back();
        auto& owner{a_.type_of(operand{parent})};
        if (owner.get_data().is<types::union_t>() && TRY(needed(owner))) {
            const auto held{a_.comptime_value(a_.load_comptime(parent))};
            if (!held || known_is<ip::undefined_value>(a_.comp_.constants(), *held)) { return {}; }
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::PAYLOAD_OVERWRITTEN,
                "This writes one variant's payload over whatever the union holds, which has "
                "something to drop; assign the whole union, as `u = .{ .name = value }`");
        }
    }
    if (!TRY(needed(a_.type_of(operand{at})))) { return {}; }
    TRY(drop_known(at, {}, src));
    // Only what was written over is owed again
    std::erase_if(a_.comp_.alloc_at(at).released, [&](const auto& steps) {
        const auto shared{std::min(steps.size(), at.path.size())};
        return std::ranges::equal(gsl::span{steps}.first(shared),
                                  gsl::span{at.path}.first(shared),
                                  {},
                                  {},
                                  &comptime_step::index);
    });
    return {};
}

auto drops::drop_known(const comptime_place&            at,
                       std::vector<analyzer::part_path> taken,
                       const source&                    src,
                       stdx::option<inst_id>            local) -> result<void> {
    if (!TRY(needed(a_.type_of(operand{at})))) { return {}; }
    TRY(drop_known_parts(at, std::move(taken), src, local));
    return vacate(at, src);
}

auto drops::drop_known_parts(const comptime_place&            at,
                             std::vector<analyzer::part_path> taken,
                             const source&                    src,
                             stdx::option<inst_id>            local) -> result<void> {
    auto& type{a_.type_of(operand{at})};
    if (std::ranges::any_of(taken, &analyzer::part_path::empty) || !TRY(needed(type))) {
        return {};
    }
    auto&      pool{a_.comp_.constants()};
    const auto held{a_.comptime_value(a_.load_comptime(at))};
    if (!held || known_is<ip::undefined_value>(pool, *held)) { return {}; }

    // What holds it is taken through its parts, so only the value itself is judged
    if (a_.comp_.ctx().must_release_types.contains(&type)) {
        const auto& released{a_.comp_.alloc_at(at).released};
        const bool  done{std::ranges::any_of(released, [&](const auto& steps) {
            return steps.size() <= at.path.size() &&
                   std::ranges::equal(steps,
                                      gsl::span{at.path}.first(steps.size()),
                                      {},
                                      {},
                                      &comptime_step::index);
        })};
        const auto  name{local ? a_.record(*local).str_field() : std::string_view{}};
        const bool  named{!name.empty() && !name.starts_with("__ghoti")};
        if (!done) {
            report_unreleased(type,
                              {.made = named ? a_.src_of(*local) : src,
                               .name = named ? name : std::string_view{}});
        }
    }

    const auto un{type.get_data().as_opt<types::union_t>()};
    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto arr{type.get_data().as_opt<types::array>()};
    const bool own{a_.comp_.ctx().drop_types.contains(&type)};
    // A closure drops what it took for itself
    if (const auto closure{type.get_data().as_opt<types::closure_t>()}) {
        const auto env{known_as<ip::aggregate_value>(pool, *held)};
        const auto elements{env ? env->elements : std::vector<stdx::option<ip::index>>{}};
        for (usize i{0}; i < closure->captures.size() && i < elements.size(); ++i) {
            const auto& capture{closure->captures[i]};
            const bool  kept{capture.mode == types::capture_mode::VALUE ||
                             capture.mode == types::capture_mode::OWNED};
            if (kept && elements[i]) { TRY(let_go_of(*elements[i], *capture.captured_type, src)); }
        }
        return {};
    }
    // A type's own drop needs it whole, as does anything with no parts to go through one by one
    if (own || (!un && !st && !arr)) {
        const auto decl{TRY(a_.comp_.prelude_decl(DROP_FUNCTION, a_.u_, src))};
        const auto generic{decl.as_opt<generic_ref>()};
        ASSERT(generic, "the function that drops a value is generic over its type");
        a_.comp_.note_drop_function(*generic->fn);
        auto  reached{at};
        auto& plain{*a_.comp_.ctx().pool.value_type(type)};
        auto& by_ref{a_.comp_.ctx().get_reference(types::mut::MUTABLE, plain)};
        reached.read_only = false;
        const operand self{a_.memory_address(reached, by_ref)};
        TRY(a_.call_generic(*generic->fn, {call_arg{.value = self}}, src, src));
        return {};
    }
    const auto within{[&](std::string_view name) {
        std::vector<analyzer::part_path> inside;
        for (const auto& path : taken) {
            if (path.front() == name) { inside.emplace_back(path.begin() + 1, path.end()); }
        }
        return inside;
    }};
    if (un) {
        const auto active{known_as<ip::union_value>(pool, *held)};
        if (!active) { return {}; }
        const auto index{index_of(un->field_names, active->active_field)};
        if (!index || !un->fields[*index]) { return {}; }
        auto inner{at};
        inner.path.emplace_back(comptime_step{static_cast<u32>(*index), un->fields[*index].raw()});
        return drop_known_parts(inner, within(active->active_field), src, local);
    }
    const auto count{st ? st->fields.size() : arr->len.known().value_or(0)};
    for (usize i{0}; i < count; ++i) {
        auto inner{at};
        inner.path.emplace_back(
            comptime_step{static_cast<u32>(i), st ? st->fields[i].raw() : &arr->underlying});
        const auto name{st ? st->field_names[i] : a_.comp_.lasting_name(fmt::format("{}", i))};
        TRY(drop_known_parts(inner, within(name), src, local));
    }
    return {};
}

auto drops::owns_arguments(const instance& fn) -> result<bool> {
    for (const auto param : fn.params) {
        if (TRY(needed(*param))) { return true; }
    }
    return false;
}

auto drops::drop_captures(const operand& value, const source& src) -> result<bool> {
    const auto pointee{types::pointee_of(a_.type_of(value))};
    if (pointee) { TRY(comp::drops{a_.comp_}.check_covered(*pointee)); }
    const auto closure{pointee ? pointee->get_data().as_opt<types::closure_t>() : stdx::none};
    if (!closure) { return false; }
    // One made at compile time holds only what is known, which has its own scope there
    const auto self{value.as_opt<gir::value>()};
    if (!self) { return true; }
    for (usize i{0}; i < closure->captures.size(); ++i) {
        const auto& capture{closure->captures[i]};
        const bool  kept{capture.mode == types::capture_mode::VALUE ||
                         capture.mode == types::capture_mode::OWNED};
        if (!kept || !TRY(needed(*capture.captured_type))) { continue; }
        auto&      storage{*capture.storage_type};
        const auto at{a_.builder_.emit_get_element_ptr(
            gir::value{self->data, *pointee}, {a_.usize_constant(i)}, storage)};
        TRY(call_drop({.address = gir::value{at, storage}, .pointee = &storage, .is_mutable = true},
                      src));
    }
    return true;
}

auto drops::drops_field(const types::type& type, std::string_view name) const -> bool {
    const auto& ctx{a_.comp_.ctx()};
    const auto  st{type.get_data().as_opt<types::struct_t>()};
    // A type's own drop needs it whole
    if (!st || ctx.move_only_types.contains(&type)) { return false; }
    const auto at{index_of(st->field_names, name)};
    return at && st->fields[*at] && types::needs_drop(ctx.drop_types, *st->fields[*at]);
}

auto drops::begin_temps(inst_id inst) -> result<operand> {
    if (!a_.comp_.ctx().drop_types.empty()) {
        a_.temp_scopes_.emplace_back<analyzer::temp_scope>(
            {.marker = inst, .made = {}, .known = a_.is_comptime()});
    }
    return a_.void_value();
}

auto drops::drop_made(std::vector<inst_id> made, inst_id by, const source& src) -> result<void> {
    std::ranges::reverse(made);
    return drop_each(made, by, src);
}

auto drops::drop_each(gsl::span<const inst_id> made, inst_id by, const source& src)
    -> result<void> {
    for (const auto temp : made) {
        if (a_.is_comptime()) {
            const auto held{a_.values_.find(temp)};
            const auto known{held == a_.values_.end() ? stdx::none
                                                      : held->second.as_opt<comptime_place>()};
            if (known) {
                const auto at{*known};
                TRY(drop_known(at, {}, src));
            }
            continue;
        }
        const auto slot{storage_of(temp)};
        ASSERT(slot, "a temporary is kept in a slot");
        TRY(drop_part(*slot, {.at = by, .local = temp, .type = slot->pointee}, src));
    }
    return {};
}

auto drops::analyze_drop_temps(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto marker{*as_inst(*rec.ref_field())};
    const auto carried{rec.refs_field()};
    const auto bits{rec.u32_field()};
    TRY(a_.read_result(inst));
    const auto scope{std::ranges::find(a_.temp_scopes_, marker, &analyzer::temp_scope::marker)};
    if (scope == a_.temp_scopes_.end() || scope->known != a_.is_comptime()) {
        return a_.void_value();
    }

    const auto going_on{parts_of(carried)};
    const auto goes_on{[&](inst_id made) { return std::ranges::contains(going_on, made); }};
    auto       dropped{scope->made};
    std::erase_if(dropped, goes_on);
    std::ranges::reverse(dropped);
    if (!dropped.empty()) {
        if (a_.is_comptime()) {
            for (const auto value : carried) { TRY(keep_known(value)); }
        } else {
            TRY(settle_carried(carried));
        }
        const auto& src{a_.src_of(inst)};
        TRY(drop_each(dropped, inst, src));
        a_.dropped_temps_.insert_or_assign(inst, dropped);
    }

    if ((bits & flags::TEMPS_END) != 0) {
        const auto at{std::ranges::find(a_.temp_scopes_, marker, &analyzer::temp_scope::marker)};
        auto       made{std::move(at->made)};
        a_.temp_scopes_.erase(at, a_.temp_scopes_.end());
        if ((bits & flags::TEMPS_KEPT) != 0 && !a_.temp_scopes_.empty()) {
            std::ranges::copy_if(made, std::back_inserter(a_.temp_scopes_.back().made), goes_on);
        }
    }
    return a_.void_value();
}

auto drops::parts_of(gsl::span<const ref> values) const -> std::vector<inst_id> {
    std::vector<inst_id> parts;
    std::vector<ref>     pending{values.begin(), values.end()};
    while (!pending.empty()) {
        const auto inst{as_inst(pending.back())};
        pending.pop_back();
        if (!inst || std::ranges::contains(parts, *inst)) { continue; }
        parts.emplace_back(*inst);
        if (!passes_on(*inst)) { continue; }
        uir::each_operand(
            a_.mod(), *inst, [&](ref part) { pending.emplace_back(part); }, [](auto) {});
    }
    return parts;
}

auto drops::passes_on(inst_id inst) const -> bool {
    const auto held{a_.values_.find(inst)};
    if (held == a_.values_.end()) {
        // Not analyzed yet, so its source says whether it waits for a type
        const auto t{a_.mod().tag_of(inst)};
        if (t == tag::init_struct || t == tag::init_array) {
            return !a_.record(inst).ref_field().has_value();
        }
        if (t != tag::call) { return false; }
        const auto callee{as_inst(*a_.record(inst).ref_field())};
        return callee && a_.mod().tag_of(*callee) == tag::implicit_access;
    }
    return held->second.is<anon_init>() || held->second.is<implicit_call>() ||
           held->second.is<implicit_unwrap>();
}

auto drops::makes_own(inst_id inst) const -> bool {
    const auto t{a_.mod().tag_of(inst)};
    // The arm picked at compile time may make a value, or only name one
    if (t == tag::condbr_comptime) {
        const auto given{a_.picked_values_.find(inst)};
        return given != a_.picked_values_.end() && makes_own(given->second);
    }
    if (t != tag::builtin) { return makes_value(t) || a_.operator_calls_.contains(inst); }
    // `@field(x, name)` is where the field lives
    return static_cast<syntax::builtin_t>(a_.record(inst).u32_field()) != syntax::builtin_t::FIELD;
}

auto drops::outlives_use(gsl::span<const inst_id> body, usize at) const -> bool {
    const auto& m{a_.mod()};
    auto        value{inst_ref(body[at])};
    // A call may only point at a closure it is given, as a `dyn Fn`
    const bool made_closure{m.tag_of(body[at]) == tag::closure};
    for (const auto next : body.subspan(at + 1)) {
        const auto t{m.tag_of(next)};
        bool       used{false};
        uir::each_operand(m, next, [&](ref r) { used = used || r == value; }, [](auto) {});
        if (used && (t == tag::drops || t == tag::drop_temps)) { continue; }
        if (used && passes_on(next)) {
            value = inst_ref(next);
            continue;
        }
        // At compile time a borrow isn't seen being made, so what a call may borrow is kept
        const bool calls{t == tag::call || t == tag::field_call};
        if (used) { return !takes_at_once(t) || (calls && a_.is_comptime()) || made_closure; }
        if (may_leave(t)) { return true; }
    }
    return true;
}

auto drops::keep_unused(gsl::span<const inst_id> body, usize at, operand value) -> result<operand> {
    const auto inst{body[at]};
    if (a_.temp_scopes_.empty() || a_.temp_scopes_.back().known != a_.is_comptime() ||
        !makes_own(inst)) {
        return value;
    }
    if (a_.is_comptime()) {
        const auto known{a_.comptime_value(value)};
        if (!known || a_.comp_.constants().is_type(*known) || !outlives_use(body, at)) {
            return value;
        }
        auto kept{TRY(own_known(value))};
        if (!kept.is<comptime_place>()) { return value; }
        kept.as<comptime_place>().read_only = false;
        a_.temps_.insert(inst);
        a_.temp_scopes_.back().made.emplace_back(inst);
        return kept;
    }
    const auto& src{a_.src_of(inst)};

    // `x?` gives a reference to what it unwrapped, which is the statement's own when `x` was
    if (const auto made{value.as_opt<gir::value>()};
        made && a_.mod().tag_of(inst) == tag::unwrap &&
        made->type->get_kind() == types::type_kind::REFERENCE) {
        const auto from{as_inst(*a_.record(inst).ref_field())};
        auto&      output{made->type->get_data().as<types::reference>().underlying};
        if (!from || !makes_own(*from) || !TRY(needed(output))) { return value; }
        // One it held a reference in gives that reference, to something of someone else's
        if (const auto tested{a_.values_.find(*from)}; tested != a_.values_.end()) {
            const auto shape{TRY(unwrap{a_}.unwrap_shape_of(a_.type_of(tested->second), src))};
            if (shape && types::pointee_of(*shape->output)) { return value; }
        }
        value = slot_value{
            .address = gir::value{made->data, output}, .type = &output, .is_mutable = true};
    } else if (!value.is<gir::value>() && !value.is<slot_value>()) {
        return value;
    }
    auto& type{a_.type_of(value)};
    if (types::pointee_of(type) || !TRY(needed(type)) || !outlives_use(body, at)) { return value; }

    if (!value.is<slot_value>()) {
        const auto slot{a_.spill(TRY(a_.as_runtime(value, src)), type, false)};
        value = slot_value{.address = slot.address, .type = &type, .is_mutable = true};
    }
    a_.temps_.insert(inst);
    a_.temp_scopes_.back().made.emplace_back(inst);
    a_.may_drop_ = true;
    return value;
}

auto drops::keep_borrowed(inst_id inst, place& slot) -> result<void> {
    // Each turn of an `unroll` makes its temporaries anew, so only an open statement's are kept yet
    const bool kept{std::ranges::any_of(a_.temp_scopes_, [&](const auto& scope) {
        return std::ranges::contains(scope.made, inst);
    })};
    if (a_.temp_scopes_.empty() || a_.is_comptime() || !makes_own(inst) || kept ||
        !TRY(needed(*slot.pointee))) {
        return {};
    }
    // What a call or a `?` gave a reference to belongs to someone else
    if (const auto held{a_.type_held(inst_ref(inst))}; held && types::pointee_of(*held)) {
        return {};
    }
    a_.values_.insert_or_assign(
        inst, slot_value{.address = slot.address, .type = slot.pointee.get(), .is_mutable = true});
    a_.temps_.insert(inst);
    a_.temp_scopes_.back().made.emplace_back(inst);
    a_.may_drop_ = true;
    return {};
}

auto drops::check_deferred(inst_id call) -> void {
    const auto stmt{a_.mod().defer_holding(call)};
    if (!stmt || !stmt->is<ast::defer_stmt>()) { return; }
    const auto callee{a_.callees_.find(call)};
    if (callee == a_.callees_.end() || !a_.comp_.is_prelude_source(*callee->second->owner) ||
        callee->second->owner->uir->string(
            callee->second->owner->uir->decl_at(callee->second->decl).name) != "drop") {
        return;
    }

    // Only the statement itself, as a block may do more than drop
    const auto& tree{a_.u_.source->ast};
    const auto  deferred{ast::node_id{tree.get_as<ast::defer_stmt>(*stmt).deferred}};
    const auto  written{tree.get_as_opt<ast::expr_stmt>(deferred)};
    const auto  called{written ? tree.get_as_opt<ast::call_expr>(ast::node_id{written->expression})
                               : stdx::none};
    const auto  given{called && called->arguments.size() == 1
                          ? called->arguments.front().as_opt<ast::expr_handle>()
                          : stdx::none};
    const auto  moved{given ? tree.get_as_opt<ast::move_expr>(ast::node_id{*given}) : stdx::none};
    const auto  name{moved ? tree.get_as_opt<ast::identifier_expr>(ast::node_id{moved->rhs})
                           : stdx::none};
    if (!name) { return; }

    // Only right after the declaration is it the order the scope drops in, with nothing between
    const auto declares{[&](ast::stmt_handle s) {
        const auto decl{tree.get_as_opt<ast::decl_stmt>(ast::node_id{s})};
        const auto declared{decl ? tree.get_as_opt<ast::identifier_expr>(ast::node_id{decl->name})
                                 : stdx::none};
        return declared && declared->name == name->name;
    }};
    const bool follows{std::ranges::any_of(tree.nodes_of<ast::block_stmt>(), [&](ast::node_id id) {
        const auto& written{tree.get_as<ast::block_stmt>(id).statements};
        const auto  here{std::ranges::find_if(written, [&](ast::stmt_handle s) {
            const ast::node_id at{s};
            return at.get_kind() == stmt->get_kind() && at.get_index() == stmt->get_index();
        })};
        return here != written.end() && here != written.begin() && declares(*std::prev(here));
    })};
    if (!follows) { return; }
    const source_span whole{tree.location_of(*stmt), tree.end_location_of(*stmt)};
    a_.comp_.report_warning(
        a_.u_,
        source{*stmt},
        sema::error::REDUNDANT_DROP,
        fmt::format("'{0}' is dropped at the end of its scope anyway; remove this `defer`, or "
                    "write `std.drop(move {0})` where it should go sooner",
                    name->name),
        {},
        {{.title = "Remove the `defer`", .edits = {fix_edit{.span = whole, .replacement = ""}}}});
}

auto drops::unreleased_part(const types::type& type) const -> stdx::option<const types::type&> {
    const auto& marked{a_.comp_.ctx().must_release_types};
    if (!types::must_release(marked, type)) { return stdx::none; }
    gsl::not_null<const types::type*> at{&type};
    while (!marked.contains(at.get())) {
        stdx::option<const types::type&> next;
        types::each_part(*at, [&](const types::type& part) {
            if (!next && part.get_kind() != types::type_kind::FRAME &&
                types::must_release(marked, part)) {
                next.emplace(part);
            }
        });
        if (!next) { break; }
        at = next.raw();
    }
    return *at;
}

auto drops::releases_itself(inst_id local) const -> bool {
    if (a_.mod().tag_of(local) != tag::param) { return false; }
    auto rec{a_.record(local)};
    rec.skip_str().skip_body().skip_body();
    if ((rec.u32_field() & flags::PARAM_SELF) == 0) { return false; }
    const auto type{a_.type_owned(inst_ref(local))};
    if (!type || !a_.comp_.ctx().must_release_types.contains(type.raw())) { return false; }
    // One written for any type at all knows nothing of how to release this one
    return !a_.fn_ || !comp::impls{a_.comp_}.is_for_any(*a_.fn_);
}

auto drops::released_by(inst_id inst) -> std::vector<ref> {
    std::vector<ref> released;
    const auto       given{a_.released_args_.find(inst)};
    if (given != a_.released_args_.end()) {
        for (const auto arg : given->second) {
            // `&mut x` releases `x`
            const auto made{as_inst(arg)};
            const bool lends{made && a_.mod().tag_of(*made) == tag::ref_of};
            released.emplace_back(lends ? *a_.record(*made).ref_field() : arg);
        }
    }
    if (a_.mod().tag_of(inst) != tag::field_call) { return released; }
    auto receiver{a_.type_owned(*a_.record(inst).ref_field())};
    if (const auto known{receiver ? stdx::none : known_place(*a_.record(inst).ref_field())}) {
        receiver = a_.type_of(operand{*known});
    }
    const auto pointee{receiver ? types::pointee_of(*receiver) : stdx::none};
    if (!receiver || !types::must_release(a_.comp_.ctx().must_release_types,
                                          pointee ? *pointee : *receiver,
                                          false)) {
        return released;
    }
    const auto callee{a_.callees_.find(inst)};
    if (a_.releasing_calls_.contains(inst) ||
        (callee != a_.callees_.end() && comp::entry{a_.comp_}.is_releasing(*callee->second))) {
        released.emplace_back(*a_.record(inst).ref_field());
    }
    return released;
}

auto drops::left_apart(const types::type&               type,
                       std::vector<analyzer::part_path> taken,
                       bool apart) const -> stdx::option<const types::type&> {
    const auto& marked{a_.comp_.ctx().must_release_types};
    if (!types::must_release(marked, type)) { return stdx::none; }
    if (std::ranges::any_of(taken, &analyzer::part_path::empty)) {
        return apart ? stdx::none : stdx::option<const types::type&>{type};
    }
    if (taken.empty()) { return type; }
    const auto within{[&](std::string_view name) {
        std::vector<analyzer::part_path> inside;
        for (const auto& path : taken) {
            if (path.front() == name) { inside.emplace_back(path.begin() + 1, path.end()); }
        }
        return inside;
    }};
    if (const auto un{type.get_data().as_opt<types::union_t>()}) {
        for (usize i{0}; i < un->fields.size(); ++i) {
            if (!un->fields[i]) { continue; }
            auto inside{within(un->field_names[i])};
            // The variant matched holds what wasn't taken of it, and the others only if none was
            const bool matched{!inside.empty()};
            const bool whole{std::ranges::any_of(inside, &analyzer::part_path::empty)};
            if (matched ? !apart && whole : apart) { continue; }
            if (const auto left{left_apart(*un->fields[i], std::move(inside), apart)}) {
                return left;
            }
        }
        return stdx::none;
    }
    if (!apart) { return type; }
    if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { continue; }
            if (const auto left{left_apart(*st->fields[i], within(st->field_names[i]), apart)}) {
                return left;
            }
        }
        return stdx::none;
    }
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        for (usize i{0}; i < arr->len.known().value_or(0); ++i) {
            if (const auto left{left_apart(arr->underlying, within(fmt::format("{}", i)), apart)}) {
                return left;
            }
        }
        return stdx::none;
    }
    return type;
}

auto drops::note_released(inst_id inst) -> void {
    if (!a_.is_comptime() || a_.comp_.ctx().must_release_types.empty()) { return; }
    for (const auto r : released_by(inst)) {
        const auto made{as_inst(r)};
        const auto held{made ? a_.values_.find(*made) : a_.values_.end()};
        const auto at{held == a_.values_.end() ? stdx::none
                                               : held->second.as_opt<comptime_place>()};
        if (at) {
            settle_known(*at);
        } else if (const auto part{known_place(r)}) {
            settle_known(*part);
        }
    }
}

auto drops::known_place(ref named) const -> stdx::option<comptime_place> {
    const auto [local, path]{part_of(named)};
    const auto held{local ? a_.values_.find(*local) : a_.values_.end()};
    if (held == a_.values_.end()) { return stdx::none; }
    const auto known{held->second.as_opt<comptime_place>()};
    if (!known) { return stdx::none; }
    auto                              at{*known};
    gsl::not_null<const types::type*> type{&a_.type_of(operand{at})};
    for (const auto name : path) {
        if (const auto arr{type->get_data().as_opt<types::array>()}) {
            u32 item{0};
            std::from_chars(name.data(), name.data() + name.size(), item);
            if (const auto len{arr->len.known()}; !len || item >= *len) { return stdx::none; }
            type = &arr->underlying;
            at.path.emplace_back(comptime_step{item, &arr->underlying});
            continue;
        }
        const auto st{type->get_data().as_opt<types::struct_t>()};
        const auto index{st ? index_of(st->field_names, name) : stdx::none};
        if (!index || !st->fields[*index]) { return stdx::none; }
        type = st->fields[*index].raw();
        at.path.emplace_back(comptime_step{static_cast<u32>(*index), st->fields[*index].raw()});
    }
    return at;
}

auto drops::settle_known(const comptime_place& at) -> void {
    auto& path{a_.comp_.alloc_at(at).released.emplace_back()};
    for (const auto& step : at.path) { path.emplace_back(step.index); }
}

auto drops::release_methods(const types::type& type) const -> std::vector<release_method> {
    std::vector<release_method> found;
    const auto                  n{a_.comp_.nominal_of(type)};
    if (!n || n->synthesized) { return found; }
    const auto& m{*n->owner->uir};
    const auto  space{m.namespace_of(n->inst)};
    if (!space) { return found; }
    for (const auto id : space->decls) {
        const auto& d{m.decl_at(id)};
        const auto  body{m.body(d.value_body)};
        auto        value{!body.empty() && m.tag_of(body.back()) == tag::yield
                              ? as_inst(m.data_of(body.back()).un.operand)
                              : stdx::none};
        // A method of a generic type captures the type's parameters
        if (value && m.tag_of(*value) == tag::closure) {
            value = as_inst(*record_reader{m, m.data_of(*value).pl.extra}.ref_field());
        }
        if (!value || m.tag_of(*value) != tag::func || !d.has(decl_flags::PUBLIC)) { continue; }
        record_reader rec{m, m.data_of(*value).pl.extra};
        const auto    params{params_of(m, rec.body_field())};
        const auto    ret{rec.body_field()};
        if (params.empty()) { continue; }
        record_reader self{m, m.data_of(params.front()).pl.extra};
        self.skip_str().skip_body().skip_body();
        if ((self.u32_field() & flags::PARAM_SELF) == 0) { continue; }
        const auto by{static_cast<ast::type_modifier::modifier>(self.u32_field())};
        const auto marks{[&](ast::attribute_kind kind) {
            return d.attrs_body && lists_attribute(m, m.body(*d.attrs_body), kind);
        }};
        rec.skip_body().skip_u32().skip_u32();
        const bool releases{marks(ast::attribute_kind::RELEASES) ||
                            lists_attribute(m, rec.body_field(), ast::attribute_kind::RELEASES)};
        if (!releases && by != ast::type_modifier::modifier::VALUE) { continue; }
        const bool returns_void{!ret.empty() && m.tag_of(ret.back()) == tag::yield &&
                                m.data_of(ret.back()).un.operand == to_ref(well_known::void_type)};
        found.emplace_back<release_method>(
            {.name = m.string(d.name),
             .is_simple =
                 params.size() == 1 && (returns_void || marks(ast::attribute_kind::DISCARDABLE))});
    }
    return found;
}

auto drops::release_fixes(const let_go& how, gsl::span<const release_method> methods) const
    -> std::vector<diagnostic_fix> {
    const auto  simple{std::ranges::find_if(methods, &release_method::is_simple)};
    const auto  node{how.made.as_opt<ast::node_id>()};
    const auto& tree{a_.u_.source->ast};
    if (!how.never_released || !how.part.empty() || simple == methods.end() || !node ||
        !node->is<ast::decl_stmt>()) {
        return {};
    }
    const auto end{tree.end_location_of(*node)};
    const auto indent{std::string(tree.location_of(*node).column, ' ')};
    const auto call{fmt::format("defer {}.{}();", how.name, simple->name)};
    return {{.title = fmt::format("Release it with `{}`", call),
             .edits = {fix_edit{.span        = {end, end},
                                .replacement = fmt::format("\n{}{}", indent, call)}}}};
}

auto drops::first_use() const -> stdx::option<const instance_use&> {
    if (!a_.fn_ || !a_.fn_->asked_by()) { return stdx::none; }
    gsl::not_null<const instance_use*>          use{a_.fn_->asked_by().raw()};
    std::vector<gsl::not_null<const instance*>> seen;
    while (use->by && use->by->asked_by()) {
        const gsl::not_null<const instance*> maker{use->by.raw()};
        if (std::ranges::contains(seen, maker)) { break; }
        seen.emplace_back(maker);
        use = maker->asked_by().raw();
    }
    return *use;
}

auto drops::left_by(const pattern::node& node, gsl::span<const usize> covered)
    -> result<stdx::option<const types::type&>> {
    using enum pattern::node_kind;
    using left = stdx::option<const types::type&>;
    auto& type{*node.value_type};
    if (node.kind == DEREF || !TRY(comp::drops{a_.comp_}.must_release(type, !a_.is_comptime()))) {
        return left{};
    }
    for (const auto& site : node.captures) {
        const bool kept{!match{a_}.capture_name(site.capture).empty()};
        if (kept && site.capture.modifier.is_value()) { return left{}; }
    }
    const auto un{type.get_data().as_opt<types::union_t>()};
    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto parts{un   ? un->fields
                     : st ? st->fields
                          : gsl::span<const stdx::option<types::type&>>{}};
    if (un && node.kind != VARIANT) {
        // Any variant an earlier arm didn't take may be the one it holds
        for (usize i{0}; i < parts.size(); ++i) {
            if (std::ranges::contains(covered, i) || !parts[i]) { continue; }
            if (TRY(comp::drops{a_.comp_}.must_release(*parts[i], !a_.is_comptime()))) {
                return left{*parts[i]};
            }
        }
        return left{};
    }
    const auto within{[&](usize i) {
        const auto child{std::ranges::find(node.children, i, &pattern::child::index)};
        return child == node.children.end() || !child->pattern
                   ? stdx::option<const pattern::node&>{}
                   : stdx::option<const pattern::node&>{*child->pattern};
    }};
    const auto left_in{[&](usize i, types::type& part) -> result<left> {
        if (const auto inner{within(i)}) { return left_by(*inner, {}); }
        return TRY(comp::drops{a_.comp_}.must_release(part, !a_.is_comptime())) ? left{part}
                                                                                : left{};
    }};
    if (node.kind == VARIANT) {
        return parts[node.index] ? TRY(left_in(node.index, *parts[node.index])) : left{};
    }
    if (st && node.kind == RECORD && !a_.comp_.ctx().must_release_types.contains(&type)) {
        for (usize i{0}; i < parts.size(); ++i) {
            if (!parts[i]) { continue; }
            if (const auto found{TRY(left_in(i, *parts[i]))}) { return found; }
        }
        return left{};
    }
    if (const auto arr{type.get_data().as_opt<types::array>()}; arr && node.kind == ARRAY) {
        for (usize i{0}; i < arr->len.known().value_or(0); ++i) {
            if (const auto found{TRY(left_in(i, arr->underlying))}) { return found; }
        }
        return left{};
    }
    return left{type};
}

auto drops::ways_to_release(const types::type&              type,
                            gsl::span<const release_method> methods,
                            const source&                   src) -> std::string {
    std::vector<std::string> quoted;
    for (const auto& m : methods) { quoted.emplace_back(fmt::format("`{}`", m.name)); }
    std::string called;
    if (!quoted.empty()) {
        const auto last{std::exchange(quoted.back(), {})};
        quoted.pop_back();
        called = quoted.empty() ? fmt::format("call {}", last)
                                : fmt::format("call {} or {}", fmt::join(quoted, ", "), last);
    }
    const auto n{a_.comp_.nominal_of(type)};
    const auto is{[&](std::string_view iface) {
        if (!n) { return false; }
        const auto found{unwrap{a_}.prelude_impl(*n->type, iface, src)};
        return found && *found;
    }};
    if (!n || is("Future")) {
        return called.empty() ? "`.await` it" : fmt::format("`.await` it, or {}", called);
    }
    if (is("Stream")) { return "take its items with `for`, or await `std.async.cancel_stream`"; }
    return called.empty() ? "release it" : called;
}

auto drops::report_unreleased(const types::type& type, const let_go& how) -> void {
    // These hand a value on or are how one is dropped, which whoever calls them answers for
    constexpr std::array HANDS_ON{std::string_view{"mem_forget"},
                                  std::string_view{"mem_read"},
                                  std::string_view{"mem_replace"},
                                  std::string_view{"retire"},
                                  std::string_view{"retire_in_place"},
                                  std::string_view{"stop_dropped"}};
    const auto           within{a_.fn_ ? a_.u_.uir->string(a_.u_.uir->decl_at(a_.fn_->decl).name)
                                       : std::string_view{}};
    const bool           in_prelude{a_.comp_.is_prelude_source(a_.u_)};
    if (in_prelude && (!a_.fn_ || a_.fn_->impl || within.starts_with("__ghoti") ||
                       std::ranges::contains(HANDS_ON, within))) {
        return;
    }
    const auto& ctx{a_.comp_.ctx()};
    const auto  found{unreleased_part(type)};
    const auto& root{found ? *found : type};
    const auto  shown{ctx.type_display_name(root)};
    const auto  methods{release_methods(root)};
    const auto  ways{ways_to_release(root, methods, how.made)};
    const auto  what{
        &root == &type
            ? fmt::format("a '{}'", shown)
            : fmt::format("a '{}', which holds a '{}'", ctx.type_display_name(type), shown)};
    const auto message{
        how.is_captured
            ? fmt::format("The closure takes '{0}', {1} that must be released, but a call of it "
                          "only borrows what it captured, so nothing in it could; lend it as "
                          "`&mut {0}`, or pass it as an argument",
                          how.name,
                          what)
        : how.is_overwritten
            ? fmt::format("This writes over {}, which must be released first; {}, or "
                          "take it with `std.mem.replace`",
                          what,
                          ways)
        : how.name.empty()
            ? fmt::format(
                  "This makes {}, which must be released, and lets it go; {}, or hand it on",
                  what,
                  ways)
            : fmt::format("'{0}{1}' is {2}, which must be released before it goes away; {3}, or "
                          "hand it on with `move {0}{1}`",
                          how.name,
                          how.part,
                          what,
                          ways)};
    std::vector<diagnostic_note> notes;
    if (how.exit && a_.comp_.span_of(a_.u_, *how.exit) != a_.comp_.span_of(a_.u_, how.made)) {
        notes.emplace_back(a_.comp_.located_note(a_.u_, *how.exit, "it is let go of here"));
    }

    // One let go of inside a generic is for whoever made the instance with this type to fix
    const auto made{first_use()};
    if (made && made->u.get() != &a_.u_) {
        DISCARD(a_.comp_.report(
            *made->u,
            made->src,
            sema::error::UNRELEASED_VALUE,
            message,
            a_.comp_.located_note(a_.u_, how.made, "the value is let go of by this")));
        return;
    }
    DISCARD(a_.comp_.report(a_.u_,
                            how.made,
                            sema::error::UNRELEASED_VALUE,
                            message,
                            notes.empty() ? stdx::option<diagnostic_note>{}
                                          : stdx::option<diagnostic_note>{notes.front()},
                            release_fixes(how, methods)));
}

auto drops::drop_item(inst_id made, const source& src) -> result<void> {
    const auto& held{a_.values_.at(made)};
    if (auto& type{a_.type_of(held)};
        !a_.is_comptime() && TRY(comp::drops{a_.comp_}.must_release(type, !a_.is_comptime()))) {
        report_unreleased(type, {.made = src});
    }
    if (const auto known{held.as_opt<comptime_place>()}; known && a_.is_comptime()) {
        const auto at{*known};
        return drop_known(at, {}, src);
    }
    const auto slot{storage_of(made)};
    if (!slot || a_.is_comptime()) { return {}; }
    return call_drop(*slot, src);
}

auto drops::analyze_drop_subject(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto construct{*as_inst(*rec.ref_field())};
    const auto scope{
        std::ranges::find(a_.subject_scopes_, construct, &analyzer::subject_scope::construct)};
    if (scope == a_.subject_scopes_.end()) { return a_.void_value(); }
    const auto subjects{scope->subjects};
    for (const auto& subject : subjects) {
        // A place it names keeps its value, which its own scope drops
        if (!a_.temps_.contains(subject.value)) { continue; }
        const auto held{a_.values_.find(subject.value)};
        if (held == a_.values_.end()) { continue; }
        // One `unroll` turn may test a type with something to drop, and the next one without
        if (!TRY(needed(a_.type_of(held->second)))) { continue; }
        if (const auto known{held->second.as_opt<comptime_place>()}; known && a_.is_comptime()) {
            const auto at{*known};
            TRY(drop_known(at, subject.taken, a_.src_of(inst)));
            continue;
        }
        const auto slot{storage_of(subject.value)};
        if (a_.is_comptime()) { continue; }
        if (subject.let_go && !a_.terminated()) {
            report_unreleased(*subject.let_go, {.made = a_.src_of(inst)});
        }
        ASSERT(slot, "a tested temporary is kept in a slot");
        TRY(drop_rest(*slot, subject.taken, a_.src_of(inst)));
    }
    return a_.void_value();
}

auto drops::drop_rest(const place& slot, std::vector<analyzer::part_path> taken, const source& src)
    -> result<void> {
    auto& type{*slot.pointee};
    if (std::ranges::any_of(taken, &analyzer::part_path::empty) || !TRY(needed(type))) {
        return {};
    }
    if (taken.empty()) { return call_drop(slot, src); }
    if (a_.comp_.ctx().drop_impl_types.contains(&type)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_MOVE,
            fmt::format("This captures a part of a '{}' by value, which its own `drop` needs; "
                        "capture it by reference, as `|&x|`",
                        a_.comp_.ctx().type_display_name(type)));
    }

    // What of `taken` lies in the part named `name`
    const auto within{[&](std::string_view name) {
        std::vector<analyzer::part_path> inside;
        for (const auto& path : taken) {
            if (path.front() == name) { inside.emplace_back(path.begin() + 1, path.end()); }
        }
        return inside;
    }};
    if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        const auto names{std::vector(st->field_names.begin(), st->field_names.end())};
        for (const auto name : names) {
            TRY(drop_rest(TRY(a_.field_place(slot, name, src)), within(name), src));
        }
        return {};
    }
    if (const auto un{type.get_data().as_opt<types::union_t>()}) {
        const auto names{std::vector(un->field_names.begin(), un->field_names.end())};
        const auto fields{std::vector(un->fields.begin(), un->fields.end())};
        const auto after{a_.new_segment()};
        const auto branch{a_.runtime_branch()};
        for (usize i{0}; i < names.size(); ++i) {
            auto inside{within(names[i])};
            if (inside.empty() || !fields[i]) { continue; }
            const auto active{a_.new_segment()};
            const auto next{a_.new_segment()};
            a_.builder_.emit_cond_goto(a_.is_active_variant(slot.address, i), active, next);
            a_.switch_to(active);
            const auto payload{a_.union_payload(slot.address, i, *fields[i])};
            TRY(drop_rest({.address = payload, .pointee = fields[i].raw(), .is_mutable = true},
                          std::move(inside),
                          src));
            a_.emit_goto(after);
            a_.switch_to(next);
        }
        TRY(call_drop(slot, src));
        a_.emit_goto(after);
        a_.switch_to(after);
        return {};
    }
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        auto&      item{arr->underlying};
        const auto len{arr->len.known().value_or(0)};
        for (usize i{0}; i < len; ++i) {
            const gir::value at{
                a_.builder_.emit_get_element_ptr(slot.address, {a_.usize_constant(i)}, item), item};
            TRY(drop_rest({.address = at, .pointee = &item, .is_mutable = true},
                          within(fmt::format("{}", i)),
                          src));
        }
    }
    return {};
}

auto drops::captured_parts(const pattern::node& node) -> result<std::vector<analyzer::part_path>> {
    std::vector<analyzer::part_path> parts;
    const auto                       walk{[&](this const auto&           self,
                                              const pattern::node&       at,
                                              const analyzer::part_path& path) -> result<void> {
        // What a reference or a pointer leads to is someone else's
        if (at.kind == pattern::node_kind::DEREF) { return {}; }
        for (const auto& site : at.captures) {
            // `|_|` keeps nothing, so its part stays with what is matched
            if (match{a_}.capture_name(site.capture).empty()) { continue; }
            if (site.capture.modifier.is_value() && !site.behind_deref &&
                TRY(needed(site.value_type))) {
                parts.emplace_back(path);
            }
        }
        for (const auto& child : at.children) {
            if (!child.pattern) { continue; }
            auto inner{path};
            inner.emplace_back(child.name.empty()
                                   ? a_.comp_.lasting_name(fmt::format("{}", child.index))
                                   : child.name);
            TRY(self(*child.pattern, inner));
        }
        return {};
    }};
    TRY(walk(node, {}));
    return parts;
}

auto drops::through_raw(ref lhs) const -> bool {
    const auto& m{a_.mod()};
    auto        at{as_inst(lhs)};
    while (at) {
        const auto t{m.tag_of(*at)};
        // `@field(p, name)` is a field of what `p` points at
        const bool by_name{t == tag::builtin && !makes_own(*at)};
        const auto args{by_name ? a_.record(*at).skip_u32().refs_field() : gsl::span<const ref>{}};
        const auto object{!args.empty() ? stdx::option<ref>{args.front()}
                          : t == tag::field_ptr || t == tag::field_val || t == tag::elem_ptr
                              ? a_.record(*at).ref_field()
                          : t == tag::deref || t == tag::load
                              ? stdx::option<ref>{m.data_of(*at).un.operand}
                          : t == tag::elem_val ? stdx::option<ref>{m.data_of(*at).bin.lhs}
                                               : stdx::none};
        const auto type{a_.type_held(object.value_or(inst_ref(*at)))};
        if (type && type->get_kind() == types::type_kind::POINTER) { return true; }
        at = object ? as_inst(*object) : stdx::none;
    }
    return false;
}

auto drops::drop_replaced(inst_id inst, const place& slot) -> result<void> {
    const auto lhs{a_.mod().data_of(inst).bin.lhs};
    if (a_.comp_.ctx().drop_types.empty() || slot.packed || slot.lane) { return {}; }
    const auto written{as_inst(lhs)};
    const auto object{written && a_.mod().tag_of(*written) == tag::field_ptr
                          ? a_.type_held(*a_.record(*written).ref_field())
                          : stdx::none};
    const auto pointee{object ? types::pointee_of(*object) : stdx::none};
    const auto owner{pointee ? stdx::option<const types::type&>{*pointee} : object};
    // Another variant's payload may be what is there, whatever this one holds
    const bool payload{owner && owner->get_data().is<types::union_t>() &&
                       types::needs_drop(a_.comp_.ctx().drop_types, *owner)};
    if ((!payload && !TRY(needed(*slot.pointee))) || through_raw(lhs)) { return {}; }
    a_.may_drop_ = true;
    return drop_part(
        slot,
        {.at = inst, .local = inst, .type = slot.pointee, .written = lhs, .is_payload = payload},
        a_.src_of(inst));
}

auto drops::take_pack(pack_ref pack) -> result<std::vector<operand>> {
    auto elements{a_.packs_[pack.index]};
    if (!a_.is_comptime() || only_asks()) { return elements; }
    for (auto& element : elements) {
        const auto known{element.as_opt<comptime_place>()};
        if (!known || !TRY(needed(a_.type_of(element)))) { continue; }
        const auto at{*known};
        element = a_.load_comptime(at);
        // Asked for its type first and its value next, so it is only noted as taken
        a_.taken_packs_.insert(pack.index);
    }
    return elements;
}

auto drops::check_lent_closure(ref value, const types::type& to, const source& src)
    -> result<void> {
    const auto made{as_inst(value)};
    const auto fn{to.get_data().as_opt<types::function>()};
    if (!made || a_.mod().tag_of(*made) != tag::closure || !fn || !fn->erased) { return {}; }
    const auto held{a_.values_.find(*made)};
    if (held == a_.values_.end() || !TRY(needed(a_.type_of(held->second)))) { return {}; }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::ILLEGAL_MOVE,
                           fmt::format("A '{}' only points at the closure it is made from, and "
                                       "nothing would drop what this one took; bind the closure "
                                       "with a `let` of its own first",
                                       a_.comp_.ctx().type_display_name(to)));
}

auto drops::let_go_of(const place& replaced, const source& src) -> result<void> {
    auto& type{*replaced.pointee};
    if (!TRY(needed(type))) { return {}; }
    return call_drop(replaced, src);
}

auto drops::let_go_of(ip::index replaced, types::type& type, const source& src) -> result<void> {
    if (!TRY(needed(type))) { return {}; }
    return drop_known(a_.comp_.new_alloc({.type                = type,
                                          .contents            = {.whole = replaced, .parts = {}},
                                          .frame               = a_.frame_,
                                          .runtime_depth       = a_.absolute_runtime_depth(),
                                          .keeps_comptime_type = false}),
                      {},
                      src);
}

auto drops::check_emptied(inst_id store, const operand& value) -> result<void> {
    const auto lhs{a_.mod().data_of(store).bin.lhs};
    const auto known{a_.comptime_value(value)};
    if (a_.comp_.ctx().drop_types.empty() || !known ||
        !known_is<ip::undefined_value>(a_.comp_.constants(), *known) ||
        a_.comp_.is_prelude_source(a_.u_) || through_raw(lhs)) {
        return {};
    }
    const auto target{a_.type_held(lhs)};
    const auto referent{target ? types::pointee_of(*target) : stdx::none};
    const bool through{target && target->get_kind() == types::type_kind::REFERENCE};
    const auto type{through ? referent : target};
    if (!type || !types::needs_drop(a_.comp_.ctx().drop_types, *type)) { return {}; }

    // A local and a field of one are known to be empty from there on
    auto at{as_inst(lhs)};
    while (at && a_.mod().tag_of(*at) == tag::field_ptr) {
        const auto object{*a_.record(*at).ref_field()};
        const auto held{a_.type_held(object)};
        if (held && types::pointee_of(*held)) { break; }
        at = as_inst(object);
    }
    const auto t{at && !through ? a_.mod().tag_of(*at) : tag::unreachable};
    if (t == tag::alloc_mut || t == tag::alloc_comptime || t == tag::param || t == tag::bind ||
        t == tag::let_value) {
        return {};
    }
    return a_.comp_.report(
        a_.u_,
        a_.src_of(store),
        sema::error::ILLEGAL_MOVE,
        fmt::format("This leaves no '{}' here, where whoever owns it still drops one; put another "
                    "in its place, as `std.mem.replace` does",
                    a_.comp_.ctx().type_display_name(*type)));
}

auto drops::drop_discarded(inst_id inst) -> result<void> {
    if (a_.comp_.ctx().drop_types.empty()) { return {}; }
    auto named{a_.mod().data_of(inst).un.operand};
    if (const auto read{as_inst(named)}; read && a_.mod().tag_of(*read) == tag::load) {
        named = a_.mod().data_of(*read).un.operand;
    }
    const auto local{as_inst(named)};
    if (!local) { return {}; }
    const auto t{a_.mod().tag_of(*local)};
    if (t != tag::let_value && t != tag::alloc_mut && t != tag::param && t != tag::bind) {
        return {};
    }
    const auto held{a_.values_.find(*local)};
    if (held == a_.values_.end() || held->second.is<ip::index>() ||
        !TRY(needed(a_.type_of(held->second)))) {
        return {};
    }
    if (const auto known{held->second.as_opt<comptime_place>()}) {
        return a_.is_comptime() ? drop_known(*known, {}, a_.src_of(inst)) : result<void>{};
    }
    if (a_.is_comptime()) { return {}; }
    a_.may_drop_ = true;
    return drop_local(inst, named);
}

auto drops::check_direct_call(const types::type& iface, std::string_view name, const source& src)
    -> result<void> {
    if (a_.comp_.is_prelude_source(a_.u_) || name != DROP_METHOD ||
        !comp::drops{a_.comp_}.is_drop(iface)) {
        return {};
    }
    const auto  early{sema::builtin_display_name(*a_.u_.source, "drop")};
    const auto& tree{a_.u_.source->ast};
    const auto  node{src.as_opt<ast::node_id>()};
    const auto  call{node ? tree.get_as_opt<ast::call_expr>(*node) : stdx::none};
    const auto  method{call ? tree.get_as_opt<ast::dot_expr>(ast::node_id{call->function})
                            : stdx::none};
    const auto  named{method ? tree.get_as_opt<ast::identifier_expr>(method->object) : stdx::none};
    std::vector<diagnostic_fix> fixes;
    if (named && call->arguments.empty()) {
        fixes.emplace_back<diagnostic_fix>(
            {.title = fmt::format("Drop it with `{}`", early),
             .edits = {{.span        = a_.comp_.span_of(a_.u_, src),
                        .replacement = fmt::format("{}(move {})", early, named->name)}}});
    }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::DIRECT_DROP_CALL,
        fmt::format("`drop` runs on its own where a value's scope ends, so calling it would drop "
                    "the value twice; release one early with `{}(move x)`",
                    early),
        stdx::none,
        std::move(fixes));
}

auto drops::may_drop(inst_id inst) -> result<bool> {
    if (a_.may_drop_ || a_.comp_.ctx().drop_types.empty()) { return a_.may_drop_; }
    const auto t{a_.mod().tag_of(inst)};
    const auto bound{t == tag::store ? as_inst(a_.mod().data_of(inst).bin.lhs)
                                     : stdx::option<inst_id>{inst}};
    if (!bound || (t != tag::store && t != tag::let_value && t != tag::bind)) { return false; }
    const auto held{a_.values_.find(*bound)};
    if (held == a_.values_.end()) { return false; }
    a_.may_drop_ = TRY(needed(a_.type_of(held->second)));
    return a_.may_drop_;
}

auto drops::emission_point() -> analyzer::emission {
    auto& segment{*a_.builder_.get_segment()};
    if (segment.empty()) { return {.segment = &segment}; }
    return {.segment = &segment, .last = *segment.get_instructions().back()};
}

auto drops::taken_parts() -> const analyzer::taken_parts_t& {
    if (a_.taken_parts_) { return *a_.taken_parts_; }
    auto&       parts{a_.taken_parts_.emplace()};
    const auto& m{a_.mod()};
    // A part moved out by name, by a method that takes `self`, or by leaving with it
    const auto note{[&](ref taken) {
        auto [at, path]{part_of(taken)};
        if (!at || path.empty()) { return; }
        auto& known{parts[*at]};
        if (!std::ranges::contains(known, path)) { known.emplace_back(std::move(path)); }
    }};
    // Any use of a field may be what takes it, which the move check then tells apart
    const auto scan{[&](this const auto& self, gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            const auto t{m.tag_of(inst)};
            const auto quiet{[](ref) {}};
            // Set to `undefined`, a part is dropped and leaves nothing
            if (t == tag::store && m.data_of(inst).bin.rhs == to_ref(well_known::undefined)) {
                note(m.data_of(inst).bin.lhs);
            }
            if (may_take(t)) {
                uir::each_operand(m, inst, note, self);
            } else {
                uir::each_operand(m, inst, quiet, self);
            }
        }
    }};
    scan(a_.whole_body_);
    return parts;
}

auto drops::note_emitted(inst_id inst) -> void {
    a_.emitted_after_[inst].emplace_back(emission_point());
}

auto comp::drops::settle_held(types::type& type) -> result<void> {
    // Resolving what a type holds is what marks each part that implements `Drop`
    std::vector<gsl::not_null<types::type*>> pending{&type};
    std::vector<gsl::not_null<types::type*>> seen;
    while (!pending.empty()) {
        auto& next{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, gsl::not_null{&next})) { continue; }
        seen.emplace_back(&next);
        const auto& data{next.get_data()};
        if (const auto arr{data.as_opt<types::array>()}) {
            pending.emplace_back(&arr->underlying);
            continue;
        }
        if (const auto n{c_.nominal_of(next)}) {
            TRY(c_.require_fields(*n->owner, n->owner->uir->src_of(n->inst), next));
            TRY(settle_release(*n));
        }
        if (const auto st{data.as_opt<types::struct_t>()}) {
            for (const auto field : st->fields) {
                if (field) { pending.emplace_back(field.raw()); }
            }
        }
        if (const auto un{data.as_opt<types::union_t>()}) {
            for (const auto field : un->fields) {
                if (field) { pending.emplace_back(field.raw()); }
            }
        }
        if (const auto closure{data.as_opt<types::closure_t>()}) {
            for (const auto& capture : closure->captures) {
                pending.emplace_back(capture.captured_type);
            }
        }
    }
    return {};
}

auto comp::drops::needed(types::type& type) -> result<bool> {
    if (const auto known{c_.needs_drop_.find(&type)}; known != c_.needs_drop_.end()) {
        return known->second;
    }
    TRY(settle_held(type));
    const bool needs{types::needs_drop(c_.ctx_.drop_types, type)};
    if (!c_.release_cycle_) { c_.needs_drop_.insert_or_assign(&type, needs); }
    return needs;
}

auto comp::drops::must_release(types::type& type, bool frames) -> result<bool> {
    TRY(settle_held(type));
    return types::must_release(c_.ctx_.must_release_types, type, frames);
}

auto comp::drops::release_condition(const nominal& n) -> gsl::span<const inst_id> {
    // The last body of an aggregate's record
    gsl::span<const inst_id> last;
    uir::each_operand(
        *n.owner->uir, n.inst, [](ref) {}, [&](gsl::span<const inst_id> body) { last = body; });
    return last;
}

auto comp::drops::mark_released(nominal& n) -> void {
    if (!always_released(n)) {
        const auto t{n.synthesized ? tag::str : n.owner->uir->tag_of(n.inst)};
        if (t != tag::struct_decl && t != tag::union_decl && t != tag::enum_decl) { return; }
        // One that asks about the types it holds waits until those are known
        if (!release_condition(n).empty()) { n.release = nominal::release_state::UNKNOWN; }
        return;
    }
    add_released(n);
}

auto comp::drops::add_released(const nominal& n) -> void {
    const auto add{[&](const types::type& type) {
        c_.ctx_.must_release_types.insert(&type);
        c_.ctx_.drop_types.insert(&type);
        c_.ctx_.move_only_types.insert(&type);
    }};
    add(*n.type);
    for (const auto mut :
         {types::mut::MUTABLE, types::mut::VOLATILE, types::mut::CONSTANT_VOLATILE}) {
        auto key{n.type->get_key()};
        key.set_mut(mut);
        add(*c_.ctx_.pool[key]);
    }
}

auto comp::drops::settle_release(nominal& n) -> result<void> {
    using enum nominal::release_state;
    if (n.release == SETTLED) { return {}; }
    // A type that holds a list of itself is whatever its other parts make it
    if (n.release == ASKING) {
        c_.release_cycle_ = true;
        return {};
    }
    const bool outer{std::exchange(c_.release_cycle_, false)};
    n.release = ASKING;
    analyzer a{c_, *n.owner};
    a.enter(n);
    const auto  body{release_condition(n)};
    const auto& src{n.owner->uir->src_of(body.back())};
    const auto  held{a.eval_comptime(body)};
    if (!held) {
        n.release = SETTLED;
        return stdx::err{held.error()};
    }
    const auto known{a.comptime_value(*held)};
    const auto answer{known ? known_as<bool>(c_.constants(), *known) : stdx::none};
    if (!answer) {
        n.release = SETTLED;
        return c_.report(*n.owner,
                         src,
                         sema::error::ILLEGAL_ATTRIBUTE,
                         "Attribute 'must_release' takes a 'bool' known at compile time");
    }
    if (*answer) { add_released(n); }
    // An answer that counted on one still open is asked for again
    n.release         = !*answer && c_.release_cycle_ && outer ? UNKNOWN : SETTLED;
    c_.release_cycle_ = outer;
    return {};
}

auto comp::drops::is_drop(const types::type& iface) -> bool {
    const auto n{c_.nominal_of(iface)};
    return iface.get_kind() == types::type_kind::INTERFACE && n && n->declaring_decl &&
           c_.is_prelude_source(*n->owner) &&
           n->owner->uir->string(n->owner->uir->decl_at(*n->declaring_decl).name) == DROP;
}

auto comp::drops::names_drop(const impl_entry& entry) -> bool {
    const auto&   m{*entry.owner->uir};
    record_reader rec{m, m.data_of(entry.inst).pl.extra};
    rec.skip_body();
    auto                 body{rec.body_field()};
    std::vector<inst_id> seen;
    // Follows an alias of `std.Drop` to the name it stands for
    while (!body.empty() && m.tag_of(body.back()) == tag::yield) {
        const auto named{as_inst(m.data_of(body.back()).un.operand)};
        if (!named || std::ranges::contains(seen, *named)) { return false; }
        seen.emplace_back(*named);
        const auto t{m.tag_of(*named)};
        if (t == tag::field_val) {
            record_reader field{m, m.data_of(*named).pl.extra};
            return field.skip_ref().str_field() == DROP;
        }
        if (t != tag::decl_val) { return false; }
        const auto& d{m.decl_at(decl_id{m.data_of(*named).un.aux})};
        if (m.string(d.name) == DROP) { return true; }
        body = m.body(d.value_body);
    }
    return false;
}

auto comp::drops::mark(nominal& n) -> result<void> {
    // A layer adds impls of its own, so the list grows with the program
    for (; c_.drop_impls_seen_ < c_.impls_.size(); ++c_.drop_impls_seen_) {
        const auto entry{c_.impls_[c_.drop_impls_seen_]};
        if (!entry->negative && names_drop(*entry)) { c_.drop_impls_.emplace_back(entry); }
    }
    if (n.type->get_kind() == types::type_kind::INTERFACE) { return {}; }
    for (const auto entry : c_.drop_impls_) {
        if (!TRY(comp::impls{c_}.targets(*entry, n))) { continue; }
        // Another interface may be named `Drop` too
        const auto iface{TRY(comp::impls{c_}.impl_interface(*entry, {}))};
        if (iface && !is_drop(*iface)) { continue; }
        c_.ctx_.drop_types.insert(n.type);
        c_.ctx_.drop_impl_types.insert(n.type);
        c_.ctx_.move_only_types.insert(n.type);
        break;
    }
    mark_released(n);
    return check_fields(n);
}

auto comp::drops::check_fields(const nominal& n) -> result<void> {
    const auto st{n.type->get_data().as_opt<types::struct_t>()};
    const auto un{n.type->get_data().as_opt<types::union_t>()};
    if (!st && !un) { return {}; }
    const auto how{[&] -> std::string_view {
        if (st) {
            return st->is_c_abi ? "an `extern struct`" : st->is_packed ? "a `packed struct`" : "";
        }
        return un->is_c_abi      ? "an `extern union`"
               : un->is_packed   ? "a `packed union`"
               : un->is_untagged ? "a union with no tag"
                                 : "";
    }()};
    if (how.empty()) { return {}; }
    const auto fields{st ? st->fields : un->fields};
    const auto names{st ? st->field_names : un->field_names};
    for (usize i{0}; i < fields.size(); ++i) {
        if (!fields[i] || !types::needs_drop(c_.ctx_.drop_types, *fields[i])) { continue; }
        return c_.report(
            *n.owner,
            n.owner->uir->src_of(n.inst),
            sema::error::UNDROPPABLE_FIELD,
            fmt::format("Field '{}' is a '{}', which has something to drop, but nothing drops the "
                        "fields of {}; hold a raw pointer to it, or use a plain struct",
                        i < names.size() ? names[i] : std::string_view{},
                        c_.ctx_.type_display_name(*fields[i]),
                        how));
    }
    return {};
}

auto comp::drops::check_covered(types::type& type) -> result<void> {
    const auto n{c_.nominal_of(type)};
    if (!n || !c_.ctx_.drop_types.contains(n->type)) { return {}; }
    for (const auto entry : c_.drop_impls_) {
        if (!TRY(comp::impls{c_}.targets(*entry, *n))) { continue; }
        const auto& u{*entry->owner};
        const auto& src{u.uir->src_of(entry->inst)};
        auto&       iface{*TRY(c_.prelude_type(DROP, u, src))};
        if (TRY(comp::conformance{c_}.implements(*n->type, iface))) { return {}; }
        return c_.report(u,
                         src,
                         sema::error::ILLEGAL_DROP_IMPL,
                         fmt::format("This impl's `where` clause leaves out '{}', which would then "
                                     "never be released; have it hold for every instance",
                                     c_.ctx_.type_display_name(type)));
    }
    return {};
}

auto comp::drops::always_released(const nominal& n) -> bool {
    const auto t{n.synthesized ? tag::str : n.owner->uir->tag_of(n.inst)};
    if (t != tag::struct_decl && t != tag::union_decl && t != tag::enum_decl) { return false; }
    record_reader rec{*n.owner->uir, n.owner->uir->data_of(n.inst).pl.extra};
    const auto    marked{t == tag::enum_decl ? flags::ENUM_MUST_RELEASE : flags::AGG_MUST_RELEASE};
    return (rec.u32_field() & marked) != 0;
}

auto comp::drops::check_impl(const impl_entry& entry, const types::type& target) -> void {
    const auto& u{*entry.owner};
    const auto& src{u.uir->src_of(entry.inst)};
    const auto  reported{[&](std::string message) {
        DISCARD(c_.report(u, src, sema::error::ILLEGAL_DROP_IMPL, std::move(message)));
    }};
    if (is_derived(entry)) {
        return reported("`Drop` isn't derived: a type's fields are dropped without it, and an impl "
                        "says what else there is to release");
    }
    if (entry.negative) {
        return reported("A type has something to drop or it doesn't, so nothing can opt out of "
                        "`Drop`; hold the value behind a raw pointer to manage it by hand");
    }
    if (!names_drop(entry)) {
        return reported("An impl of `Drop` must name the interface `Drop`, as `std.Drop`, since "
                        "types are marked by it before anything is resolved");
    }
    if (!comp::impls{c_}.targets_nominal(entry)) {
        return reported("Only a struct, a union or an enum can implement `Drop`");
    }
    if (const auto n{c_.nominal_of(target)}; n && always_released(*n)) {
        reported(fmt::format("'{}' is `@[must_release]`, so nothing lets go of it for `Drop` to "
                             "run; keep the one that says how it is released",
                             n->name));
    }
}

} // namespace ghoti::sema::analysis
