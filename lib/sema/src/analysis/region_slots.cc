#include "region_slots.hh"

#include <algorithm>
#include <concepts>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "conformance.hh"
#include "dyn.hh"
#include "impls.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

namespace {

// Whether `inst` is the `Item` of a type parameter `I`, written `I.Item`
[[nodiscard]] auto is_item(const module_t& m, inst_id inst) -> bool {
    // `&I.Item` is lowered as a borrow of the field
    if (m.tag_of(inst) != tag::field_val && m.tag_of(inst) != tag::field_ptr) { return false; }
    const auto of{as_inst(*record_reader{m, m.data_of(inst).pl.extra}.ref_field())};
    return of && (m.tag_of(*of) == tag::capture || m.tag_of(*of) == tag::param);
}

using slot_kind = region_slot::kind;
using term_kind = region_term::kind;

// What a type body evaluates to
[[nodiscard]] auto yielded(const module_t& m, gsl::span<const inst_id> body) -> stdx::option<ref> {
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    return m.data_of(body.back()).un.operand;
}

struct func_record {
    std::vector<inst_id>     params;
    gsl::span<const inst_id> ret;
};

[[nodiscard]] auto writes_through(const types::type& t) -> bool {
    return !t.is_constant() || t.is_poly();
}

// What a constructor written as `inst` is declared as, through aliases of it, empty when unknown
[[nodiscard]] auto name_behind(const module_t& m, inst_id inst) -> std::string_view {
    ankerl::unordered_dense::set<inst_id> seen;
    while (seen.insert(inst).second) {
        if (m.tag_of(inst) == tag::field_val) {
            record_reader rec{m, m.data_of(inst).pl.extra};
            return rec.skip_ref().str_field();
        }
        if (m.tag_of(inst) != tag::decl_val) { return {}; }
        const auto& d{m.decl_at(decl_id{m.data_of(inst).un.aux})};
        const auto  value{yielded(m, m.body(d.value_body))};
        const auto  next{value ? as_inst(*value) : stdx::none};
        const bool  alias{next &&
                          (m.tag_of(*next) == tag::decl_val || m.tag_of(*next) == tag::field_val)};
        if (!alias) { return m.string(d.name); }
        inst = *next;
    }
    return {};
}

// The call of a constructor that a name such as `const Guard = MutexGuard(T, L)` stands for
[[nodiscard]] auto alias_of(const module_t& m, inst_id name) -> stdx::option<ref> {
    const auto& d{m.decl_at(decl_id{m.data_of(name).un.aux})};
    if (!d.has(decl_flags::CONSTANT) || !d.value_body) { return stdx::none; }
    const auto value{yielded(m, m.body(d.value_body))};
    const auto made{value ? as_inst(*value) : stdx::none};
    const bool calls{made && (m.tag_of(*made) == tag::call || m.tag_of(*made) == tag::field_call)};
    return calls ? value : stdx::none;
}

// Whether a call of `name` is what made `n`, rather than one that only gives it back
[[nodiscard]] auto names_maker(std::string_view name, const nominal& n) -> bool {
    if (name.empty() || !n.creator) { return name.empty(); }
    const auto& m{*n.creator->owner->uir};
    return m.string(m.decl_at(n.creator->decl).name) == name;
}

// Points what an alias leaves unwritten at its name, as a region there would change every use
auto note_alias(gsl::span<region_term> terms, inst_id name) -> void {
    for (auto& term : terms) {
        if (!term.at) { continue; }
        term.at      = name;
        term.partial = true;
    }
}

// Whether `a.b.c` starts from what a builtin gives, as `@typeInfo(T).slice.child` does
[[nodiscard]] auto is_computed(const module_t& m, inst_id inst) -> bool {
    while (m.tag_of(inst) == tag::field_val) {
        record_reader rec{m, m.data_of(inst).pl.extra};
        const auto    object{as_inst(*rec.ref_field())};
        if (!object) { return false; }
        inst = *object;
    }
    return m.tag_of(inst) == tag::builtin;
}

// What a reference or a slice borrows
[[nodiscard]] auto borrowed_by(const types::type& t) -> stdx::option<const types::type&> {
    const auto& data{t.get_data()};
    if (const auto borrow{data.as_opt<types::reference>()}) { return borrow->underlying; }
    if (const auto view{data.as_opt<types::slice>()}) { return view->underlying; }
    return stdx::none;
}

[[nodiscard]] auto func_of(const module_t& m, inst_id func) -> func_record {
    record_reader rec{m, m.data_of(func).pl.extra};
    func_record   out;
    // What the parameters' types share is lowered among them
    for (const auto inst : rec.body_field()) {
        if (m.tag_of(inst) == tag::param) { out.params.emplace_back(inst); }
    }
    out.ret = rec.body_field();
    return out;
}

// Every `return` in `body`, at any depth
auto returns_in(const module_t& m, gsl::span<const inst_id> body, std::vector<inst_id>& out)
    -> void {
    for (const auto inst : body) {
        const auto t{m.tag_of(inst)};
        if (t == tag::ret || t == tag::ret_value) { out.emplace_back(inst); }
        if (t == tag::func) { continue; }
        uir::each_operand(
            m,
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> inner) { returns_in(m, inner, out); });
    }
}

// The one type that a function such as `fn(comptime T: type): type { return Result(T, E); }` gives
struct alias_record {
    std::vector<inst_id> params;
    ref                  given;
};

[[nodiscard]] auto alias_maker(const module_t& m, inst_id called) -> stdx::option<alias_record> {
    if (m.tag_of(called) != tag::decl_val) { return stdx::none; }
    const auto& d{m.decl_at(decl_id{m.data_of(called).un.aux})};
    if (!d.has(decl_flags::CONSTANT) || !d.value_body) { return stdx::none; }
    const auto value{yielded(m, m.body(d.value_body))};
    const auto func{value ? as_inst(*value) : stdx::none};
    if (!func || m.tag_of(*func) != tag::func) { return stdx::none; }

    // Regions of its own are left out by a call that names none
    if (m.regions_declared_by(*func)) { return stdx::none; }
    record_reader rec{m, m.data_of(*func).pl.extra};
    rec.skip_body().skip_body();
    const auto body{rec.body_field()};
    // Which of several is taken isn't known here, nor whether one that calls itself goes on
    std::vector<inst_id> returned;
    returns_in(m, body, returned);
    const auto returns{[&](inst_id inst) { return m.tag_of(inst) == tag::ret; }};
    const auto ret{std::ranges::find_if(body, returns)};
    if (ret == body.end() || returned.size() != 1) { return stdx::none; }
    const auto given{m.data_of(*ret).un.operand};
    const auto made{as_inst(given)};
    if (!made || (m.tag_of(*made) != tag::call && m.tag_of(*made) != tag::field_call)) {
        return stdx::none;
    }
    return alias_record{.params = func_of(m, *func).params, .given = given};
}

struct param_record {
    gsl::span<const inst_id>     type;
    bool                         is_self{false};
    ast::type_modifier::modifier modifier{};
};

[[nodiscard]] auto param_of(const module_t& m, inst_id param) -> param_record {
    record_reader rec{m, m.data_of(param).pl.extra};
    rec.skip_str();
    const auto type{rec.body_field()};
    rec.skip_body();
    const auto bits{rec.u32_field()};
    return {.type     = type,
            .is_self  = (bits & flags::PARAM_SELF) != 0,
            .modifier = static_cast<ast::type_modifier::modifier>(rec.u32_field())};
}

// Every region the type at `written` names, at any depth
[[nodiscard]] auto regions_in(const module_t& m, stdx::option<ref> written)
    -> std::vector<uir::region_ref> {
    std::vector<uir::region_ref>          out;
    std::vector<inst_id>                  pending;
    ankerl::unordered_dense::set<inst_id> seen;
    const auto                            visit{[&](ref r) {
        const auto inst{as_inst(r)};
        if (inst && seen.insert(*inst).second) { pending.emplace_back(*inst); }
    }};
    if (written) { visit(*written); }
    while (!pending.empty()) {
        const auto inst{pending.back()};
        pending.pop_back();
        const auto named{m.regions_named_by(inst)};
        out.insert(out.end(), named.begin(), named.end());
        uir::each_operand(m, inst, visit, [&](gsl::span<const inst_id> body) {
            for (const auto nested : body) { visit(inst_ref(nested)); }
        });
    }
    return out;
}

} // namespace

auto region_term::same_region(const region_term& other) const noexcept -> bool {
    if (param && other.param) { return *param == *other.param && param_slot == other.param_slot; }
    if (what != other.what || what == kind::UNWRITTEN || what == kind::LOST) { return false; }
    const auto same_type{[&] {
        return type.has_value() == other.type.has_value() && (!type || *type == *other.type);
    }};
    switch (what) {
    case kind::STATIC:
    case kind::SELF:   return true;
    case kind::DECLARED:
        return owner && other.owner && owner->index == other.owner->index && scope == other.scope &&
               index == other.index;
    case kind::HELD: {
        // Told apart only by one that both know, as what says less may be of either
        const bool apart{origin && other.origin && origin->unit == other.origin->unit &&
                         origin->maker == other.origin->maker &&
                         origin->param != other.origin->param};
        return index == other.index && same_type() && !apart;
    }
    case kind::HIDDEN: return same_type();
    default:           return false;
    }
}

auto signature_regions::flows(u32 longer, u32 shorter) const -> bool {
    return longer == shorter || regions[longer].what == term_kind::STATIC ||
           std::ranges::contains(outlives[longer], shorter);
}

auto region_slots::is_allocator(const nominal& n) -> bool {
    if (n.synthesized || n.owner->uir->tag_of(n.inst) != tag::struct_decl) { return false; }
    record_reader rec{*n.owner->uir, n.owner->uir->data_of(n.inst).pl.extra};
    return (rec.u32_field() & flags::AGG_ALLOCATOR) != 0;
}

auto region_slots::scope_of(const nominal& n) -> stdx::option<uir::region_scope_id> {
    if (n.synthesized) { return stdx::none; }
    const auto& m{*n.owner->uir};
    if (const auto own{m.regions_declared_by(n.inst)}) { return own; }
    // `fn<'r>(comptime T: type): type` may declare them for the struct it returns
    return n.creator ? m.regions_declared_by(n.creator->func) : stdx::none;
}

auto region_slots::declared_count(const nominal& n) -> usize {
    const auto scope{scope_of(n)};
    return scope ? n.owner->uir->region_scope_at(*scope).declared.size() : 0;
}

auto region_slots::argument_types(const nominal& n)
    -> std::vector<stdx::option<const types::type&>> {
    std::vector<stdx::option<const types::type&>> out;
    if (!n.creator) { return out; }
    const auto& pool{c_.constants()};
    const auto  add{[&](ip::index value) {
        auto& type{out.emplace_back()};
        if (pool.is_type(value)) { type.emplace(pool.type_at(value)); }
    }};
    for (const auto& binding : n.creator->bindings) {
        if (binding.value) { add(*binding.value); }
        for (const auto value : binding.pack_values) { add(value); }
    }
    return out;
}

auto region_slots::type_arguments(const nominal& n)
    -> std::vector<gsl::not_null<const types::type*>> {
    std::vector<gsl::not_null<const types::type*>> out;
    // A type declared inside a constructed one reads that one's arguments
    stdx::option<const nominal&> made{n};
    while (made && !made->creator) {
        made = made->enclosing ? stdx::option<const nominal&>{*made->enclosing} : stdx::none;
    }
    if (!made) { return out; }
    for (const auto& type : argument_types(*made)) {
        if (type) { out.emplace_back(type.raw()); }
    }
    return out;
}

auto region_slots::parts_holding(const types::type& t, usize index)
    -> std::vector<std::pair<gsl::not_null<const types::type*>, usize>> {
    std::vector<std::pair<gsl::not_null<const types::type*>, usize>> out;
    stdx::option<const types::type&>                                 at{t};
    // Which of `inner`, one after the other, the slot lies in
    const auto enter{[&](const auto& inner) {
        at.reset();
        for (const auto& part : inner) {
            const auto count{slot_count(*part)};
            if (index < count) {
                at.emplace(*part);
                return;
            }
            index -= count;
        }
    }};
    while (at) {
        out.emplace_back(at.raw(), index);
        const auto& data{at->get_data()};
        if (const auto array{data.as_opt<types::array>()}) {
            at.emplace(array->underlying);
        } else if (const auto pointee{borrowed_by(*at)}) {
            if (index == 0) { break; }
            --index;
            at.emplace(*pointee);
        } else if (const auto st{data.as_opt<types::struct_t>()}; st && st->is_anonymous) {
            std::vector<gsl::not_null<const types::type*>> fields;
            for (const auto& field : st->fields) {
                if (field) { fields.emplace_back(field.raw()); }
            }
            enter(fields);
        } else if (const auto n{c_.nominal_of(*at)}) {
            const auto own{own_count(*n)};
            if (index < own) { break; }
            index -= own;
            enter(type_arguments(*n));
        } else {
            break;
        }
    }
    return out;
}

auto region_slots::borrows_unnamed(const nominal& n) -> hidden_borrow {
    const auto& known{c_.unnamed_borrows_};
    if (const auto found{known.find(n.type)}; found != known.end()) { return found->second; }
    // A type reached again through its own fields adds nothing to what it is known by
    c_.unnamed_borrows_.insert_or_assign(n.type, hidden_borrow::NONE);
    ++c_.slots_depth_;
    const auto done{gsl::finally([&] { --c_.slots_depth_; })};

    const auto& data{n.type->get_data()};
    const auto  fields{data.visit(
        [](const types::struct_t& s) -> gsl::span<const stdx::option<types::type&>> {
            return s.fields;
        },
        [](const types::union_t& u) -> gsl::span<const stdx::option<types::type&>> {
            return u.fields;
        },
        [](const auto&) -> gsl::span<const stdx::option<types::type&>> { return {}; })};
    auto        unnamed{hidden_borrow::NONE};
    for (usize i{0}; i < fields.size() && unnamed != hidden_borrow::ANY; ++i) {
        const auto slots{fields[i] ? slots_of(*fields[i]) : std::vector<region_slot>{}};
        if (slots.empty()) { continue; }
        // A built type says nothing about where its fields came from
        if (n.synthesized) {
            unnamed = hidden_borrow::ANY;
            break;
        }
        const auto terms{field_terms(n, i)};
        for (usize s{0}; s < terms.size(); ++s) {
            const auto what{terms[s].what};
            if (what != term_kind::UNWRITTEN && what != term_kind::LOST) { continue; }
            if (terms[s].follows) { continue; }
            const bool writes{s < slots.size() && slots[s].is_mutable};
            unnamed = std::max(unnamed, writes ? hidden_borrow::MUTABLE : hidden_borrow::ANY);
        }
    }
    if (n.state == nominal_state::RESOLVED) {
        c_.unnamed_borrows_.insert_or_assign(n.type, unnamed);
    } else {
        c_.unnamed_borrows_.erase(n.type);
    }
    return unnamed;
}

auto region_slots::declared_slots(const nominal& n) -> std::vector<region_slot> {
    constexpr u8 READ{1U << 0U};
    constexpr u8 WRITTEN{1U << 1U};
    constexpr u8 ALLOCATES{1U << 2U};
    constexpr u8 BY_MUT{1U << 3U}; // by a `&mut` or a `[]mut`, not only a `mut` field behind a `&`
    const auto   slots{[&](const std::vector<u8>& uses) {
        std::vector<region_slot> out;
        out.reserve(uses.size());
        for (const auto use : uses) {
            out.emplace_back<region_slot>({.what       = slot_kind::DECLARED,
                                           .is_mutable = (use & (READ | WRITTEN)) == WRITTEN,
                                           .allocates  = (use & ALLOCATES) != 0,
                                           .is_phantom = use == 0,
                                           .writes     = (use & BY_MUT) != 0});
        }
        return out;
    }};
    if (const auto found{c_.region_uses_.find(n.type)}; found != c_.region_uses_.end()) {
        return slots(found->second);
    }
    std::vector<u8> uses(declared_count(n), is_allocator(n) ? ALLOCATES : u8{0});
    if (uses.empty()) { return {}; }
    // A type reached again through its own fields adds nothing to what it is known by
    c_.region_uses_.insert_or_assign(n.type, uses);
    ++c_.slots_depth_;
    const auto done{gsl::finally([&] { --c_.slots_depth_; })};

    const auto& data{n.type->get_data()};
    const auto  st{data.as_opt<types::struct_t>()};
    const auto  un{data.as_opt<types::union_t>()};
    const auto  fields{st ? st->fields : un ? un->fields : decltype(st->fields){}};
    const auto  own{own_terms(n)};
    for (usize i{0}; i < fields.size(); ++i) {
        const auto given{fields[i] ? slots_of(*fields[i]) : std::vector<region_slot>{}};
        const auto terms{given.empty() ? std::vector<region_term>{} : field_terms(n, i)};
        for (usize s{0}; s < given.size() && s < terms.size(); ++s) {
            for (usize k{0}; k < uses.size() && k < own.size(); ++k) {
                if (!own[k].same_region(terms[s])) { continue; }
                // One that only a handle in the field has says no more here than there
                if (given[s].allocates) {
                    uses[k] |= ALLOCATES;
                } else if (!given[s].is_phantom) {
                    if (given[s].is_mutable || given[s].writes) { uses[k] |= WRITTEN; }
                    if (given[s].writes) { uses[k] |= BY_MUT; }
                    if (!given[s].is_mutable) { uses[k] |= READ; }
                }
            }
        }
    }
    if (n.state == nominal_state::RESOLVED) {
        c_.region_uses_.insert_or_assign(n.type, uses);
    } else {
        c_.region_uses_.erase(n.type);
    }
    return slots(uses);
}

auto region_slots::owns_memory(const nominal& n) -> bool {
    auto& known{c_.memory_owners_};
    if (const auto found{known.find(n.type)}; found != known.end()) { return found->second; }
    // A type reached again through its own fields adds nothing to what it is known by
    known.insert_or_assign(n.type, false);
    ++c_.slots_depth_;
    const auto done{gsl::finally([&] { --c_.slots_depth_; })};

    const auto& data{n.type->get_data()};
    const auto  st{data.as_opt<types::struct_t>()};
    const auto  un{data.as_opt<types::union_t>()};
    const auto  count{st ? st->fields.size() : un ? un->fields.size() : 0UZ};
    bool        owns{false};
    for (usize i{0}; i < count && !owns && !n.synthesized; ++i) {
        owns = std::ranges::any_of(field_terms(n, i), [](const region_term& term) {
            return term.what == term_kind::SELF || term.what == term_kind::ORIGIN;
        });
    }
    if (n.state == nominal_state::RESOLVED) {
        known.insert_or_assign(n.type, owns);
    } else {
        known.erase(n.type);
    }
    return owns;
}

auto region_slots::own_count(const nominal& n) -> usize {
    return declared_count(n) + (borrows_unnamed(n) != hidden_borrow::NONE ? 1UZ : 0UZ) +
           (owns_memory(n) ? 1UZ : 0UZ);
}

auto region_slots::slots_of(const types::type& t) -> std::vector<region_slot> {
    if (const auto known{c_.type_slots_.find(&t)}; known != c_.type_slots_.end()) {
        return *known->second;
    }
    const bool               outer{std::exchange(c_.open_slots_, false)};
    std::vector<region_slot> out;
    add_slots(t, out);
    // A type still being worked out, or found on the way to working one out, may gain some yet
    if (!c_.open_slots_ && c_.slots_depth_ == 0) {
        c_.type_slots_.emplace(&t, c_.arena_.make<std::vector<region_slot>>(out));
    }
    c_.open_slots_ = c_.open_slots_ || outer;
    return out;
}

auto region_slots::slot_count(const types::type& t) -> usize {
    const auto known{c_.type_slots_.find(&t)};
    return known != c_.type_slots_.end() ? known->second->size() : slots_of(t).size();
}

auto region_slots::add_slots(const types::type& t, std::vector<region_slot>& out) -> void {
    using types::type_kind;
    const auto& data{t.get_data()};
    switch (t.get_kind()) {
    case type_kind::REFERENCE: return add_borrow(t, data.as<types::reference>().underlying, out);
    case type_kind::SLICE:     return add_borrow(t, data.as<types::slice>().underlying, out);
    case type_kind::ARRAY:     return add_slots(data.as<types::array>().underlying, out);
    case type_kind::STRUCT:
    case type_kind::UNION:     break;
    case type_kind::CLOSURE:
        for (const auto& capture : data.as<types::closure_t>().captures) {
            add_slots(*capture.storage_type, out);
        }
        return;
    case type_kind::FUNCTION:
        if (data.as<types::function>().erased) {
            out.emplace_back<region_slot>({.what = slot_kind::ERASED});
        } else if (const auto generic{c_.closure_generic(t)}; generic && generic->env) {
            add_slots(*generic->env->type, out);
        } else {
            c_.open_slots_ = true;
        }
        return;
    case type_kind::DYN:      out.emplace_back<region_slot>({.what = slot_kind::OBJECT}); return;
    case type_kind::FRAME:
    case type_kind::STAND_IN:
    case type_kind::AUTO:     out.emplace_back<region_slot>({.what = slot_kind::ERASED}); return;
    default:                  return;
    }

    const auto st{data.as_opt<types::struct_t>()};
    if (st && st->is_anonymous) {
        for (const auto& field : st->fields) {
            if (field) { add_slots(*field, out); }
        }
        return;
    }
    const auto n{c_.nominal_of(t)};
    if (!n) { return; }
    if (n->state != nominal_state::RESOLVED) { c_.open_slots_ = true; }
    for (const auto& slot : declared_slots(*n)) { out.emplace_back(slot); }
    if (const auto hidden{borrows_unnamed(*n)}; hidden != hidden_borrow::NONE) {
        out.emplace_back<region_slot>(
            {.what = slot_kind::UNNAMED, .is_mutable = hidden == hidden_borrow::MUTABLE});
    }
    if (owns_memory(*n)) { out.emplace_back<region_slot>({.what = slot_kind::ORIGIN}); }
    for (const auto arg : type_arguments(*n)) { add_slots(*arg, out); }
}

auto region_slots::add_borrow(const types::type&        t,
                              const types::type&        reached,
                              std::vector<region_slot>& out) -> void {
    const auto own{out.size()};
    // A `mut` field is written through a read-only borrow too
    out.emplace_back<region_slot>(
        {.what       = slot_kind::BORROW,
         .is_mutable = writes_through(t) || types::holds_mutable_field(reached),
         .writes     = writes_through(t)});
    add_slots(reached, out);
    out[own].reaches = static_cast<u32>(out.size() - own - 1);
}

auto region_slots::term_of(const unit& u, const uir::region_ref& region) -> region_term {
    switch (region.kind) {
    case uir::region_kind::STATIC: return {.what = term_kind::STATIC};
    case uir::region_kind::SELF:   return {.what = term_kind::SELF};
    case uir::region_kind::DECLARED:
        return {
            .what = term_kind::DECLARED, .index = region.index, .owner = u, .scope = region.scope};
    }
    return {.what = term_kind::LOST};
}

auto region_slots::fill(region_term::kind what, const types::type& t, std::vector<region_term>& out)
    -> void {
    const auto count{slot_count(t)};
    for (usize i{0}; i < count; ++i) {
        out.emplace_back<region_term>({.what = what, .index = static_cast<u32>(i), .type = t});
    }
}

auto region_slots::hold(const types::type& t, std::vector<region_term>& out) -> void {
    const auto count{slot_count(t)};
    for (usize i{0}; i < count; ++i) {
        out.emplace_back<region_term>(
            {.what = term_kind::HELD, .index = static_cast<u32>(i), .type = t});
    }
}

auto region_slots::own_terms(const nominal& n) -> std::vector<region_term> {
    std::vector<region_term> out;
    if (const auto scope{scope_of(n)}) {
        for (usize i{0}; i < declared_count(n); ++i) {
            out.emplace_back<region_term>({.what  = term_kind::DECLARED,
                                           .index = static_cast<u32>(i),
                                           .owner = *n.owner,
                                           .scope = *scope});
        }
    }
    if (borrows_unnamed(n) != hidden_borrow::NONE) {
        out.emplace_back<region_term>({.what = term_kind::HIDDEN, .type = *n.type});
    }
    if (owns_memory(n)) {
        out.emplace_back<region_term>({.what = term_kind::ORIGIN, .type = *n.type});
    }
    hold_arguments(n, out);
    return out;
}

auto region_slots::maker_of(const nominal& n) const -> stdx::option<type_maker> {
    stdx::option<const nominal&> made{n};
    while (made && !made->creator) {
        made = made->enclosing ? stdx::option<const nominal&>{*made->enclosing} : stdx::none;
    }
    if (!made) { return stdx::none; }
    const auto& fn{*made->creator};
    return type_maker{fn.owner, fn.func, func_of(*fn.owner->uir, fn.func).params};
}

auto region_slots::maker_of(const impl_instance& impl) const -> type_maker {
    const auto&          u{*impl.entry->owner};
    record_reader        rec{*u.uir, u.uir->data_of(impl.entry->inst).pl.extra};
    std::vector<inst_id> params;
    for (const auto param : params_of(*u.uir, rec.body_field())) { params.emplace_back(param); }
    return {&u, impl.entry->inst, std::move(params)};
}

auto region_slots::origin_of(const reading& in, inst_id inst) const -> stdx::option<type_origin> {
    const auto& m{*in.u->uir};
    const auto  unit{in.u->index};
    if (!in.params.empty() && std::ranges::contains(in.params, inst)) {
        return type_origin{unit, in.params.front(), inst};
    }
    if (!in.maker || in.maker->u.get() != in.u.get()) { return stdx::none; }
    if (std::ranges::contains(in.maker->params, inst)) {
        return type_origin{unit, in.maker->inst, inst};
    }
    // A capture is of what has its name around it, which nothing between may take
    const auto& ast{in.u->source->ast};
    const auto& src{m.src_of(inst)};
    const auto  node{src.as_opt<ast::node_id>()};
    const auto  type{src.as_opt<ast::explicit_type_id>()};
    const auto  name{node   ? ast.get_as_opt<ast::identifier_expr>(*node)
                     : type ? ast.get_as_opt<ast::identifier_expr>(*type)
                            : stdx::none};
    if (!name || m.tag_of(inst) != tag::capture) { return stdx::none; }
    for (const auto param : in.maker->params) {
        if (record_reader{m, m.data_of(param).pl.extra}.str_field() == name->name) {
            return type_origin{unit, in.maker->inst, param};
        }
    }
    return stdx::none;
}

auto region_slots::hold_arguments(const nominal& n, std::vector<region_term>& out) -> void {
    stdx::option<const nominal&> made{n};
    while (made && !made->creator) {
        made = made->enclosing ? stdx::option<const nominal&>{*made->enclosing} : stdx::none;
    }
    if (!made) { return; }
    const auto& fn{*made->creator};
    const auto  params{func_of(*fn.owner->uir, fn.func).params};
    const auto& pool{c_.constants()};
    const bool  apart{tells_apart(n)};
    const auto  add{[&](ip::index value, stdx::option<usize> of) {
        if (!pool.is_type(value)) { return; }
        const auto start{out.size()};
        hold(pool.type_at(value), out);
        if (!apart || !of || *of >= params.size()) { return; }
        for (auto& term : gsl::span{out}.subspan(start)) {
            term.origin.emplace(type_origin{fn.owner->index, fn.func, params[*of]});
        }
    }};
    for (usize i{0}; i < fn.bindings.size(); ++i) {
        if (fn.bindings[i].value) { add(*fn.bindings[i].value, i); }
        for (const auto value : fn.bindings[i].pack_values) { add(value, stdx::none); }
    }
}

auto region_slots::tells_apart(const nominal& n) -> bool {
    auto& known{c_.told_apart_};
    if (const auto found{known.find(n.type)}; found != known.end()) { return found->second; }
    std::vector<gsl::not_null<const types::type*>> twice;
    const auto                                     given{type_arguments(n)};
    for (usize i{0}; i < given.size(); ++i) {
        const bool again{std::ranges::contains(gsl::span{given}.first(i), given[i])};
        if (again && !slots_of(*given[i]).empty()) { twice.emplace_back(given[i]); }
    }
    if (twice.empty()) { return true; }

    // A field of its own type says no more than the others do
    known.insert_or_assign(n.type, true);
    const auto& data{n.type->get_data()};
    const auto  st{data.as_opt<types::struct_t>()};
    const auto  un{data.as_opt<types::union_t>()};
    const auto  count{st ? st->fields.size() : un ? un->fields.size() : 0UZ};
    bool        apart{true};
    for (usize i{0}; apart && i < count; ++i) {
        apart = std::ranges::none_of(written_terms(n, i), [&](const region_term& term) {
            return term.what == term_kind::HELD && term.type && !term.origin &&
                   std::ranges::any_of(twice,
                                       [&](const auto& type) { return *type == *term.type; });
        });
    }
    if (n.state == nominal_state::RESOLVED) {
        known.insert_or_assign(n.type, apart);
    } else {
        known.erase(n.type);
    }
    return apart;
}

auto region_slots::refers_to(const types::type& t, usize index, const types::type& reached)
    -> bool {
    std::vector<std::pair<gsl::not_null<const types::type*>, usize>>   pending{{&t, index}};
    ankerl::unordered_dense::set<std::pair<const types::type*, usize>> seen;
    while (!pending.empty()) {
        const auto [at, slot]{pending.back()};
        pending.pop_back();
        if (!seen.emplace(at.get(), slot).second) { continue; }
        const auto [part, own]{parts_holding(*at, slot).back()};
        const auto borrow{part->get_data().as_opt<types::reference>()};
        if (borrow && own == 0) {
            if (types::is_same_unqualified(borrow->underlying, reached)) { return true; }
            continue;
        }
        // A field may be all that says what a type borrows by one of its regions
        const auto n{c_.nominal_of(*part)};
        if (!n || own >= declared_count(*n)) { continue; }
        const auto  mine{own_terms(*n)};
        const auto& data{part->get_data()};
        const auto  st{data.as_opt<types::struct_t>()};
        const auto  un{data.as_opt<types::union_t>()};
        const auto  fields{st ? st->fields : un ? un->fields : decltype(st->fields){}};
        for (usize i{0}; i < fields.size(); ++i) {
            if (!fields[i]) { continue; }
            const auto terms{field_terms(*n, i)};
            const auto count{std::min(terms.size(), slots_of(*fields[i]).size())};
            for (usize s{0}; s < count; ++s) {
                if (mine[own].same_region(terms[s])) { pending.emplace_back(fields[i].get(), s); }
            }
        }
    }
    return false;
}

auto region_slots::field_body(const nominal& n, usize field)
    -> stdx::option<gsl::span<const inst_id>> {
    const auto& m{*n.owner->uir};
    const auto  t{n.synthesized ? tag::poison : m.tag_of(n.inst)};
    if (t != tag::struct_decl && t != tag::union_decl) { return stdx::none; }
    record_reader rec{m, m.data_of(n.inst).pl.extra};
    rec.skip_u32();
    if (t == tag::union_decl) { rec.skip_u32().skip_body(); }
    rec.skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    const auto count{rec.count()};
    if (field >= count) { return stdx::none; }
    for (usize i{0}; i < field; ++i) {
        rec.skip_str();
        if (t == tag::struct_decl) { rec.skip_u32().skip_body(); }
        rec.skip_body().skip_body();
    }
    rec.skip_str();
    if (t == tag::struct_decl) { rec.skip_u32(); }
    return rec.body_field();
}

auto region_slots::field_terms(const nominal& n, usize field) -> std::vector<region_term> {
    auto out{written_terms(n, field)};
    if (!tells_apart(n)) {
        for (auto& term : out) { term.origin.reset(); }
    }
    return out;
}

auto region_slots::written_terms(const nominal& n, usize field) -> std::vector<region_term> {
    std::vector<region_term> out;
    const auto&              data{n.type->get_data()};
    const auto               st{data.as_opt<types::struct_t>()};
    const auto               un{data.as_opt<types::union_t>()};
    const auto               fields{st ? st->fields : un ? un->fields : decltype(st->fields){}};
    if (field >= fields.size() || !fields[field]) { return out; }
    const auto& type{*fields[field]};

    const auto body{field_body(n, field)};
    if (!body) {
        fill(term_kind::LOST, type, out);
        return out;
    }
    read_body({.u = n.owner, .self = n, .maker = maker_of(n)}, *body, type, out);

    // A computed field type may still be made of what the type's own arguments hold
    const auto given{type_arguments(n)};
    const auto of_argument{[&](const region_term& term) -> stdx::option<region_term> {
        const auto parts{parts_holding(*term.type, term.index)};
        for (const auto& [part, index] : parts) {
            if (std::ranges::contains(given, part)) {
                return region_term{
                    .what = term_kind::HELD, .index = static_cast<u32>(index), .type = *part};
            }
        }
        // Or of something inside one, as `Child(R)` is, though an `I.Item` may be of anything
        if (term.what == term_kind::LOST) { return stdx::none; }
        for (const auto& [part, index] : parts) {
            for (const auto argument : given) {
                const auto count{slot_count(*argument)};
                for (usize slot{0}; slot < count; ++slot) {
                    if (std::ranges::any_of(parts_holding(*argument, slot), [&](const auto& inner) {
                            return inner.first == part && inner.second == index;
                        })) {
                        return region_term{.what  = term_kind::HELD,
                                           .index = static_cast<u32>(slot),
                                           .type  = *argument};
                    }
                }
            }
        }
        return stdx::none;
    }};
    for (auto& term : out) {
        const bool computed{term.what == term_kind::LOST || term.what == term_kind::HELD};
        if (!computed || !term.type) { continue; }
        const bool argument{std::ranges::any_of(
            given, [&](const auto type) { return type.get() == term.type.raw(); })};
        if (term.what == term_kind::HELD && argument) { continue; }
        if (auto of{of_argument(term)}) { term = std::move(*of); }
    }

    // What the field owns came from where the value's own memory did
    const auto slots{slots_of(type)};
    for (usize i{0}; i < slots.size() && i < out.size(); ++i) {
        const bool unsaid{out[i].what == term_kind::LOST || out[i].what == term_kind::UNWRITTEN};
        if ((slots[i].allocates && out[i].what == term_kind::SELF) ||
            (slots[i].what == slot_kind::ORIGIN && unsaid)) {
            out[i] = {.what = term_kind::ORIGIN, .type = *n.type};
        }
        for (usize k{i + 1}; k <= i + slots[i].reaches && k < out.size(); ++k) {
            // One behind a borrow is there for at least as long as the borrow
            if (out[k].what != term_kind::ORIGIN || out[i].what == term_kind::SELF) { continue; }
            out[k]         = out[i];
            out[k].follows = true;
        }
    }
    return out;
}

auto region_slots::read_body(const reading&            in,
                             gsl::span<const inst_id>  body,
                             const types::type&        t,
                             std::vector<region_term>& out) -> void {
    if (const auto written{yielded(*in.u->uir, body)}) { return read(in, *written, t, out); }
    fill(term_kind::LOST, t, out);
}

auto region_slots::self_terms(const reading& in, const types::type& self)
    -> std::vector<region_term> {
    std::vector<region_term> out;
    const auto               n{c_.nominal_of(self)};
    // `impl<'r> I for Words<'r>` calls the regions of its target by names of its own
    if (in.impl) {
        const auto&   m{*in.impl->entry->owner->uir};
        record_reader rec{m, m.data_of(in.impl->entry->inst).pl.extra};
        if (m.tag_of(in.impl->entry->inst) == tag::impl_decl) {
            rec.skip_body().skip_body();
            read_body({.u = in.impl->entry->owner, .maker = maker_of(*in.impl)},
                      rec.body_field(),
                      self,
                      out);
        }
    }
    auto own{n ? own_terms(*n) : std::vector<region_term>{}};
    if (out.empty() && n) { return own; }
    if (out.empty()) { hold(self, out); }
    for (usize i{0}; i < out.size(); ++i) {
        if (out[i].what != term_kind::UNWRITTEN && out[i].what != term_kind::LOST) { continue; }
        out[i] =
            i < own.size()
                ? own[i]
                : region_term{.what = term_kind::HELD, .index = static_cast<u32>(i), .type = self};
    }
    return out;
}

auto region_slots::read_nominal(const reading&            in,
                                inst_id                   named,
                                const nominal&            n,
                                gsl::span<const ref>      args,
                                std::vector<region_term>& out) -> void {
    const auto start{out.size()};
    const auto regions{in.u->uir->regions_named_by(named)};
    // Inside a type, its own name with no regions given is that very type
    if (regions.empty() && in.self && in.self->type == n.type) {
        auto own{self_terms(in, *n.type)};
        // Its arguments may be given in another order all the same
        const auto given{argument_types(n)};
        if (!args.empty() && given.size() == args.size() && own.size() >= own_count(n)) {
            own.resize(own_count(n));
            for (usize i{0}; i < given.size(); ++i) {
                if (given[i]) { read(in, args[i], *given[i], own); }
            }
        }
        out.insert(out.end(), own.begin(), own.end());
        return;
    }

    const auto declared{declared_count(n)};
    for (usize i{0}; i < declared; ++i) {
        out.emplace_back(regions.size() == declared
                             ? term_of(*in.u, regions[i])
                             // A type takes all of its regions or none
                             : region_term{.at = named, .partial = declared > 1});
    }
    if (borrows_unnamed(n) != hidden_borrow::NONE) {
        out.emplace_back<region_term>({.unnamed = true});
    }
    if (owns_memory(n)) {
        out.emplace_back<region_term>({.what = term_kind::ORIGIN, .type = *n.type});
    }

    // A type argument is written at its own place among those that are values
    if (const auto given{argument_types(n)}; !args.empty() && given.size() == args.size()) {
        for (usize i{0}; i < given.size(); ++i) {
            if (given[i]) { read(in, args[i], *given[i], out); }
        }
        return;
    }
    // An alias of a constructor, `Result(T)` for `std.Result(T, Error)`, takes other arguments
    if (!args.empty()) {
        out.resize(start);
        return fill(term_kind::LOST, *n.type, out);
    }
    // Beside a type nested in the same one, what that one's arguments hold is one and the same
    if (!n.creator && n.enclosing && in.self &&
        (in.self->type == n.enclosing->type ||
         (in.self->enclosing && in.self->enclosing->type == n.enclosing->type))) {
        hold_arguments(n, out);
        return;
    }
    out.resize(start + slot_count(*n.type));
}

auto region_slots::part_of_param(const reading& in, ref written) -> stdx::option<typed_terms> {
    const auto& m{*in.u->uir};
    const auto  inst{as_inst(written)};
    if (!inst) { return stdx::none; }
    if (const auto at{std::ranges::find(in.params, *inst)}; at != in.params.end()) {
        const auto index{static_cast<usize>(at - in.params.begin())};
        if (index >= in.param_types.size() || !in.param_types[index]) { return stdx::none; }
        return typed_terms{.type = in.param_types[index].get(), .terms = in.param_terms[index]};
    }

    // What a reference or a slice leads to comes after its own slot
    const auto  through{[&](typed_terms& at, const types::type& reached) {
        if (at.terms.empty()) { return false; }
        at.terms.erase(at.terms.begin());
        at.type = &reached;
        return true;
    }};
    const auto  deref{[&](typed_terms& at) {
        const auto borrow{at.type->get_data().as_opt<types::reference>()};
        return !borrow || through(at, borrow->underlying);
    }};
    const auto& d{m.data_of(*inst)};
    const auto  element{[&](ref of) -> stdx::option<typed_terms> {
        auto at{part_of_param(in, of)};
        if (!at || !deref(*at)) { return stdx::none; }
        const auto& data{at->type->get_data()};
        if (const auto array{data.as_opt<types::array>()}) {
            at->type = &array->underlying;
            return at;
        }
        const auto slice{data.as_opt<types::slice>()};
        return slice && through(*at, slice->underlying) ? at : stdx::none;
    }};
    switch (m.tag_of(*inst)) {
    case tag::load:  return part_of_param(in, d.un.operand);
    case tag::deref: {
        auto       at{part_of_param(in, d.un.operand)};
        const bool borrow{at && at->type->get_kind() == types::type_kind::REFERENCE};
        return borrow && deref(*at) ? at : stdx::none;
    }
    case tag::elem_ptr:  return element(*record_reader{m, d.pl.extra}.ref_field());
    case tag::elem_val:  return element(d.bin.lhs);
    case tag::field_ptr:
    case tag::field_val: {
        record_reader rec{m, d.pl.extra};
        auto          at{part_of_param(in, *rec.ref_field())};
        const auto    name{rec.str_field()};
        if (!at || !deref(*at)) { return stdx::none; }
        const auto st{at->type->get_data().as_opt<types::struct_t>()};
        const auto n{c_.nominal_of(*at->type)};
        const auto index{st ? index_of(st->field_names, name) : stdx::none};
        if (!n || !index || !st->fields[*index]) { return stdx::none; }
        const auto               own{own_terms(*n)};
        std::vector<region_term> terms;
        for (const auto& term : field_terms(*n, *index)) {
            const auto held{std::ranges::find_if(
                own, [&](const region_term& known) { return known.same_region(term); })};
            const auto slot{static_cast<usize>(held - own.begin())};
            if (term.what == term_kind::STATIC) {
                terms.emplace_back(term);
            } else if (held != own.end() && slot < at->terms.size()) {
                terms.emplace_back(at->terms[slot]);
            } else {
                return stdx::none;
            }
        }
        return typed_terms{.type = st->fields[*index].get(), .terms = std::move(terms)};
    }
    default: return stdx::none;
    }
}

auto region_slots::part_of_type(const reading& in, ref written) -> stdx::option<typed_terms> {
    const auto& m{*in.u->uir};
    const auto  inst{as_inst(written)};
    if (!inst) { return stdx::none; }
    if (m.tag_of(*inst) == tag::type_of) {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (rec.count() != 1) { return stdx::none; }
        const auto operand{yielded(m, rec.body_field())};
        return operand ? part_of_param(in, *operand) : stdx::none;
    }
    // `@typeInfo(X).reference.child`, and so on for a slice or an array
    if (m.tag_of(*inst) != tag::field_val) { return stdx::none; }
    record_reader rec{m, m.data_of(*inst).pl.extra};
    const auto    kind_of{as_inst(*rec.ref_field())};
    if (rec.str_field() != "child" || !kind_of || m.tag_of(*kind_of) != tag::field_val) {
        return stdx::none;
    }
    record_reader kind{m, m.data_of(*kind_of).pl.extra};
    const auto    info{as_inst(*kind.ref_field())};
    if (!info || m.tag_of(*info) != tag::builtin) { return stdx::none; }
    stdx::option<ref> of;
    uir::each_operand(m, *info, [&](ref r) { of = r; }, [](auto) {});
    auto part{of ? part_of_type(in, *of) : stdx::none};
    if (!part) { return stdx::none; }
    const auto& data{part->type->get_data()};
    if (const auto array{data.as_opt<types::array>()}) {
        part->type = &array->underlying;
        return part;
    }
    const auto borrow{data.as_opt<types::reference>()};
    const auto slice{data.as_opt<types::slice>()};
    if ((!borrow && !slice) || part->terms.empty()) { return stdx::none; }
    part->type = borrow ? &borrow->underlying : &slice->underlying;
    part->terms.erase(part->terms.begin());
    return part;
}

auto region_slots::read(const reading&            in,
                        ref                       written,
                        const types::type&        t,
                        std::vector<region_term>& out) -> void {
    using types::type_kind;
    if (slots_of(t).empty()) { return; }
    const auto  inst{as_inst(written)};
    const auto& m{*in.u->uir};
    if (!inst) { return fill(term_kind::LOST, t, out); }

    const auto  kind{t.get_kind()};
    const auto& data{t.get_data()};
    const auto  borrow{[&] {
        const auto regions{m.regions_named_by(*inst)};
        out.emplace_back(regions.empty() ? region_term{.at = *inst}
                                         : term_of(*in.u, regions.front()));
    }};
    const auto  part{[&](bool second = false) {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (second) { rec.skip_ref(); }
        return *rec.ref_field();
    }};

    switch (m.tag_of(*inst)) {
    // `&T` given as an argument is lowered as a borrow of the type
    case tag::ref_of:
    case tag::ref_type:
        if (kind == type_kind::FUNCTION) {
            // `&dyn Fn(...)` is `dyn Fn(...)`, so either may name what the function captured
            const auto callable{as_inst(part())};
            const bool inner{!callable || !m.regions_named_by(*callable).empty()};
            if (!inner && !m.regions_named_by(*inst).empty()) { return borrow(); }
            return read(in, part(), t, out);
        }
        if (kind != type_kind::REFERENCE) { break; }
        borrow();
        {
            const auto& reached{data.as<types::reference>().underlying};
            const auto  own{out.size()};
            read(in, part(), reached, out);
            const bool object{reached.get_kind() == type_kind::DYN && out.size() == own + 1};
            // `&'r dyn I` holds nothing that ends before `'r`
            if (object &&
                (out[own].what == term_kind::UNWRITTEN || out[own].what == term_kind::LOST)) {
                out[own]         = out[own - 1];
                out[own].follows = true;
            }
        }
        return;
    case tag::dyn_type:
        if (kind != type_kind::DYN) { break; }
        return borrow();
    case tag::fn_type:
        if (kind != type_kind::FUNCTION) { break; }
        return borrow();
    case tag::slice_type:
    case tag::slice_type_aligned:
        if (kind != type_kind::SLICE) { break; }
        borrow();
        return read(in, part(), data.as<types::slice>().underlying, out);
    case tag::array_type:
        if (kind != type_kind::ARRAY) { break; }
        return read(in, part(true), data.as<types::array>().underlying, out);
    case tag::tuple_type: {
        const auto    st{data.as_opt<types::struct_t>()};
        record_reader rec{m, m.data_of(*inst).pl.extra};
        const auto    elements{rec.refs_field()};
        if (!st || elements.size() != st->fields.size()) { break; }
        for (usize i{0}; i < elements.size(); ++i) {
            if (st->fields[i]) { read(in, elements[i], *st->fields[i], out); }
        }
        return;
    }
    case tag::with_regions: {
        if (const auto n{c_.nominal_of(t)}) { return read_nominal(in, *inst, *n, {}, out); }
        break;
    }
    case tag::call: {
        const auto n{c_.nominal_of(t)};
        if (!n) { break; }
        record_reader rec{m, m.data_of(*inst).pl.extra};
        const auto    called{as_inst(*rec.ref_field())};
        rec.skip_ref();
        const auto args{rec.refs_field()};
        // An alias takes other arguments, `Result(T)` for `std.Result(T, Error)`
        const auto alias{called ? alias_maker(m, *called) : stdx::none};
        if (alias && alias->params.size() == args.size() && m.regions_named_by(*inst).empty()) {
            const alias_call call{.params = alias->params, .args = args, .from = &in};
            const auto       start{out.size()};
            // One declared in the type around it may name that type bare
            const auto name{decl_id{m.data_of(*called).un.aux}};
            const auto scope{in.self && in.self->owner.get() == in.u.get()
                                 ? m.namespace_of(in.self->inst)
                                 : stdx::none};
            const bool within{scope && std::ranges::contains(scope->decls, name)};
            read({.u     = in.u,
                  .self  = within ? in.self : stdx::none,
                  .impl  = within ? in.impl : stdx::none,
                  .maker = in.maker,
                  .alias = call},
                 alias->given,
                 t,
                 out);
            note_alias(gsl::span{out}.subspan(start), *inst);
            return;
        }
        if (called && !names_maker(name_behind(m, *called), *n)) { break; }
        return read_nominal(in, *inst, *n, args, out);
    }
    case tag::field_call: {
        const auto n{c_.nominal_of(t)};
        if (!n) { break; }
        record_reader rec{m, m.data_of(*inst).pl.extra};
        rec.skip_ref();
        if (!names_maker(rec.str_field(), *n)) { break; }
        rec.skip_u32().skip_ref();
        return read_nominal(in, *inst, *n, rec.refs_field(), out);
    }
    case tag::decl_val: {
        const auto aliased{alias_of(m, *inst)};
        const auto n{c_.nominal_of(t)};
        if (n && (!aliased || !m.regions_named_by(*inst).empty())) {
            return read_nominal(in, *inst, *n, {}, out);
        }
        if (aliased) {
            const auto start{out.size()};
            read(in, *aliased, t, out);
            note_alias(gsl::span{out}.subspan(start), *inst);
            return;
        }
        // An alias such as `const Text = []'static u8` says what its own type does
        const auto& d{m.decl_at(decl_id{m.data_of(*inst).un.aux})};
        if (!d.has(decl_flags::CONSTANT) || !d.value_body) { break; }
        const auto value{yielded(m, m.body(d.value_body))};
        if (!value || !as_inst(*value) || *value == written) { break; }
        const auto start{out.size()};
        read({.u = in.u}, *value, t, out);
        note_alias(gsl::span{out}.subspan(start), *inst);
        return;
    }
    case tag::field_val:
        if (is_computed(m, *inst)) {
            const auto child{part_of_type(in, written)};
            if (!child || child->terms.size() != slot_count(t)) { break; }
            out.insert(out.end(), child->terms.begin(), child->terms.end());
            return;
        }
        [[fallthrough]];
    case tag::own_type:
        if (const auto n{c_.nominal_of(t)}) { return read_nominal(in, *inst, *n, {}, out); }
        break;
    case tag::condbr:
    case tag::condbr_comptime: {
        // `if (Z) [:0]'self T else []'self T` says it in whichever arm gave the type
        record_reader rec{m, m.data_of(*inst).pl.extra};
        rec.skip_ref();
        std::vector<region_term> said;
        // An impl in another module has instructions of its own, numbered alike
        const bool own{in.self && in.self->owner == in.u};
        const auto picked{own ? in.self->picked_arms.find(*inst)
                              : decltype(nominal::picked_arms)::const_iterator{}};
        const bool known{own && picked != in.self->picked_arms.end()};
        for (u32 arm{0}; arm < 2; ++arm) {
            const auto               value{yielded(m, rec.body_field())};
            std::vector<region_term> terms;
            if (known && picked->second != (arm == 0)) { continue; }
            if (!value || !as_inst(*value)) { continue; }
            read(in, *value, t, terms);
            if (std::ranges::contains(terms, term_kind::LOST, &region_term::what)) { continue; }
            if (said.empty()) {
                said = std::move(terms);
            } else if (!std::ranges::equal(said, terms, [](const auto& a, const auto& b) {
                           return a.same_region(b) || (a.what == term_kind::UNWRITTEN &&
                                                       b.what == term_kind::UNWRITTEN);
                       })) {
                said.clear();
                break;
            }
        }
        if (said.empty()) { break; }
        out.insert(out.end(), said.begin(), said.end());
        return;
    }
    case tag::builtin: {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (static_cast<syntax::builtin_t>(rec.u32_field()) != syntax::builtin_t::THIS) { break; }
        if (in.any_self) { return hold(t, out); }
        const auto own{self_terms(in, t)};
        out.insert(out.end(), own.begin(), own.end());
        return;
    }
    case tag::type_of: {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (rec.count() != 1) { break; }
        const auto operand{yielded(m, rec.body_field())};
        const auto reached{operand ? part_of_param(in, *operand) : stdx::none};
        const auto start{out.size()};
        // A pack has no one type, though its slots are known
        const auto pack{operand ? std::ranges::find(in.params, as_inst(*operand))
                                : in.params.end()};
        const auto place{static_cast<usize>(pack - in.params.begin())};
        if (!reached && place < in.param_terms.size() &&
            in.param_terms[place].size() == slot_count(t)) {
            out.insert(out.end(), in.param_terms[place].begin(), in.param_terms[place].end());
            return;
        }
        if (!reached || reached->terms.size() != slot_count(t)) {
            fill(term_kind::LOST, t, out);
            for (auto& term : gsl::span{out}.subspan(start)) { term.at.emplace(*inst); }
            return;
        }
        out.insert(out.end(), reached->terms.begin(), reached->terms.end());
        return;
    }
    // A type parameter, which holds whatever the type it is given does
    case tag::capture:
    case tag::param:
        if (in.alias) {
            const auto& call{*in.alias};
            const auto  at{std::ranges::find(call.params, *inst)};
            if (at != call.params.end()) {
                return read(
                    *call.from, call.args[static_cast<usize>(at - call.params.begin())], t, out);
            }
        }
        if (const auto n{c_.nominal_of(t)}; n && in.self && in.self->type == n->type) {
            return read_nominal(in, *inst, *n, {}, out);
        }
        {
            const auto start{out.size()};
            hold(t, out);
            const auto origin{origin_of(in, *inst)};
            for (auto& term : gsl::span{out}.subspan(start)) {
                term.outer  = m.tag_of(*inst) == tag::capture;
                term.origin = origin;
            }
        }
        return;
    default: break;
    }
    // Where it is worked out says what it may borrow from
    const auto start{out.size()};
    fill(term_kind::LOST, t, out);
    const bool called{m.tag_of(*inst) == tag::call || m.tag_of(*inst) == tag::field_call};
    // The `Item` of a type parameter `I` is no more than `I` says
    const bool of_param{is_item(m, *inst)};
    for (auto& term : gsl::span{out}.subspan(start)) {
        if (called || of_param) { term.at.emplace(*inst); }
    }
}

namespace {

// Notes in `out` which arguments a call of `func` ends the contents of, as its attributes say
auto mark_ending(const module_t& m, inst_id func, signature_regions& out) -> void {
    const auto on_success{params_marked(m, func, flags::PARAM_ON_SUCCESS)};
    for (const auto bit : {flags::PARAM_ENDS_CONTENTS, flags::PARAM_INVALIDATES}) {
        for (const auto place : params_marked(m, func, bit)) {
            if (place >= out.params.size()) { continue; }
            out.params[place].mark(bit, std::ranges::contains(on_success, place));
        }
    }
}

// Whether `param` is a `&mut` to a type that is only known where the function is called
[[nodiscard]] auto is_generic_mut(const module_t& m, const param_record& param) -> bool {
    const auto written{yielded(m, param.type)};
    const auto inst{written ? as_inst(*written) : stdx::none};
    if (!inst || m.tag_of(*inst) != tag::ref_type) { return false; }
    const auto reached{*record_reader{m, m.data_of(*inst).pl.extra}.ref_field()};
    const auto of{as_inst(reached)};
    if (!of) { return reached == to_ref(well_known::auto_type); }
    return m.tag_of(*of) == tag::param || m.tag_of(*of) == tag::capture;
}

// A call through an interface may do to `&mut self` whatever an impl does
auto mark_generic_self(signature_regions& out) -> void {
    if (out.params.empty() || out.params.front().slots.empty()) { return; }
    const auto& type{out.params.front().type};
    if (type && type->get_kind() == types::type_kind::REFERENCE && !type->is_constant()) {
        out.params.front().mark(flags::PARAM_INVALIDATES);
    }
}

// Numbers the regions of one signature as it meets them
class region_numbering {
  public:
    region_numbering(signature_regions& out, bool apart) noexcept : out_{out}, apart_{apart} {}

    // The number of each of `terms`, the slots of one type
    [[nodiscard]] auto number(gsl::span<const region_term> terms) -> std::vector<u32> {
        std::vector<u32> out;
        for (const auto& term : terms) {
            out.emplace_back(term.follows && !out.empty() ? out.back() : number(term));
        }
        return out;
    }

    // Whether some type parameters bound to one type were told apart, and nothing says less of them
    [[nodiscard]] auto is_apart() const -> bool {
        bool several{false};
        for (const auto& a : held_) {
            for (const auto& b : held_) {
                auto either{b};
                either.origin.reset();
                if (!a.same_region(either) || a.origin == b.origin) { continue; }
                // One without a word on it may be of any of them, as may another maker's
                if (!a.origin || !b.origin || a.same_region(b)) { return false; }
                several = true;
            }
        }
        return several;
    }
    auto note(const region_term& term) -> void {
        if (apart_ && term.what == term_kind::HELD) { held_.emplace_back(term); }
    }

    [[nodiscard]] auto number(const region_term& term) -> u32 {
        note(term);
        if (term.origin && !apart_) {
            auto either{term};
            either.origin.reset();
            return number(either);
        }
        const auto found{std::ranges::find_if(
            out_.regions, [&](const region_term& known) { return known.same_region(term); })};
        if (found != out_.regions.end()) { return static_cast<u32>(found - out_.regions.begin()); }
        out_.regions.emplace_back(term);
        return static_cast<u32>(out_.regions.size() - 1);
    }

  private:
    signature_regions&       out_;
    bool                     apart_;
    std::vector<region_term> held_;
};

} // namespace

auto region_slots::signature_of(const instance& fn, bool apart) -> signature_regions {
    const auto self{fn.self_type ? c_.nominal_of(*fn.self_type) : fn.scope};
    auto       out{signature_of(written_signature{
        .owner     = fn.owner,
        .func      = fn.func,
        .params    = {fn.params.begin(), fn.params.end()},
        .result    = fn.generator ? fn.generator->type.get() : fn.return_type.get(),
        .infers    = fn.infers_return || fn.generator,
        .output    = fn.generator && !fn.infers_return
                         ? stdx::option<const types::type&>{*fn.generator->yields}
                         : stdx::none,
        .self      = self ? stdx::option<const nominal&>{*self} : stdx::none,
        .self_type = fn.self_type ? stdx::option<const types::type&>{*fn.self_type} : stdx::none,
        .impl      = fn.impl ? stdx::option<const impl_instance&>{*fn.impl} : stdx::none,
        .bindings  = fn.bindings,
        .bounds    = fn.bounds,
        .captures  = fn.captures,
        .decl      = fn.is_literal ? stdx::none : stdx::option<decl_id>{fn.decl},
        .apart     = apart,
    })};

    const auto& decl{fn.owner->uir->decl_at(fn.decl)};
    if (!fn.is_literal && decl.attrs_body) {
        out.is_disjoint = out.is_disjoint || lists_attribute(*fn.owner->uir,
                                                             fn.owner->uir->body(*decl.attrs_body),
                                                             ast::attribute_kind::DISJOINT);
    }

    // An impl's method says what its interface's does
    const auto iface{fn.impl && fn.impl->interface ? c_.nominal_of(*fn.impl->interface)
                                                   : stdx::none};
    if (!iface) { return out; }
    const auto name{fn.owner->uir->string(fn.owner->uir->decl_at(fn.decl).name)};
    // A default does no more to `self` than the impl's own methods, which are marked if they do
    const auto changes_self{[&] {
        return std::ranges::any_of(
            comp::dyn{c_}.interface_methods(*iface), [&](const interface_method& method) {
                const auto  written{impls::written_in(*fn.impl->entry, method.name)};
                const auto  body{conformance{c_}.body_method_for(*fn.impl, method.name)};
                const auto& of{written || !body ? *fn.impl->entry->owner->uir
                                                : *body->owner->owner->uir};
                const auto  own{written ? declared_func(of, of.decl_at(*written))
                                : body  ? stdx::option<inst_id>{body->func}
                                        : stdx::none};
                return own && std::ranges::contains(
                                  params_marked(of, *own, flags::PARAM_ENDS_CONTENTS), 0UZ);
            });
    }};
    for (const auto& method : comp::dyn{c_}.interface_methods(*iface)) {
        const bool own{method.func == fn.func && iface->owner.get() == fn.owner.get()};
        if (method.name != name && !own) { continue; }
        mark_ending(*iface->owner->uir, method.func, out);
        if (own && changes_self()) { mark_generic_self(out); }
    }
    return out;
}

auto region_slots::signature_of(const written_signature& fn) -> signature_regions {
    signature_regions out;
    region_numbering  numbering{out, fn.apart};
    const auto&       m{*fn.owner->uir};
    const auto        written{func_of(m, fn.func)};
    const auto&       ret{*fn.result};
    const auto&       self{fn.self};
    out.result_slots = slots_of(ret);
    out.result_type.emplace(ret);

    std::vector<std::vector<region_term>>         param_terms(written.params.size());
    std::vector<stdx::option<const types::type&>> param_types(written.params.size());
    reading                                       in{.u           = fn.owner,
                                                     .impl        = fn.impl,
                                                     .params      = written.params,
                                                     .param_terms = param_terms,
                                                     .param_types = param_types};
    if (self) { in.self = *self; }
    const auto within{fn.decl ? m.decl_at(*fn.decl).owner : stdx::none};
    if (within && fn.impl && *within == fn.impl->entry->inst) {
        in.maker = maker_of(*fn.impl);
    } else if (within && self && *within == self->inst && self->owner == fn.owner) {
        in.maker = maker_of(*self);
    }

    const auto identify{[&](usize param) {
        auto& terms{param_terms[param]};
        for (u32 s{0}; s < terms.size(); ++s) {
            const bool unsaid{terms[s].what == term_kind::LOST ||
                              terms[s].what == term_kind::UNWRITTEN};
            if (!unsaid || terms[s].param) { continue; }
            terms[s].param.emplace(written.params[param]);
            terms[s].param_slot = s;
        }
    }};
    // A compile-time parameter takes no slot at all
    usize gir{0};
    for (usize i{0}; i < written.params.size(); ++i) {
        const bool runtime{i >= fn.bindings.size() || fn.bindings[i].has_slot};
        const auto param{param_of(m, written.params[i])};
        auto&      terms{param_terms[i]};
        auto&      added{
            out.params.emplace_back<signature_regions::parameter>({.inst = written.params[i]})};
        if (!runtime || gir >= fn.params.size()) { continue; }
        if (i < fn.bindings.size() && fn.bindings[i].pack_size) {
            // A pack borrows wherever any of its values does
            for (usize left{*fn.bindings[i].pack_size}; left > 0 && gir < fn.params.size();
                 --left) {
                const auto& type{*fn.params[gir++]};
                const auto  slots{slots_of(type)};
                added.slots.insert(added.slots.end(), slots.begin(), slots.end());
                read_body(in, param.type, type, terms);
                terms.resize(added.slots.size(), region_term{.what = term_kind::LOST});
            }
            identify(i);
            added.regions = numbering.number(gsl::span{std::as_const(terms)});
            continue;
        }
        const auto& type{*fn.params[gir++]};
        added.type.emplace(type);
        param_types[i].emplace(type);
        added.slots = slots_of(type);
        if (param.is_self && fn.self_type) {
            if (type.get_kind() == types::type_kind::REFERENCE) {
                const auto regions{m.regions_named_by(written.params[i])};
                terms.emplace_back(regions.empty() ? region_term{.at = written.params[i]}
                                                   : term_of(*fn.owner, regions.front()));
            }
            if (type.get_kind() != types::type_kind::POINTER) {
                const auto own{self_terms(in, *fn.self_type)};
                terms.insert(terms.end(), own.begin(), own.end());
            }
        } else {
            read_body(in, param.type, type, terms);
        }
        terms.resize(added.slots.size(), region_term{.what = term_kind::LOST});
        identify(i);
        added.regions = numbering.number(gsl::span{std::as_const(terms)});
    }

    std::vector<region_term> result;
    in.any_self = fn.required || fn.any_self;
    if (fn.infers) {
        fill(term_kind::LOST, ret, result);
        // A frame's type ends with what it gives, which the signature does write
        if (fn.output) {
            const auto given{slot_count(*fn.output)};
            if (given <= result.size()) {
                result.resize(result.size() - given);
                read_body(in, written.ret, *fn.output, result);
            }
        }
    } else {
        read_body(in, written.ret, ret, result);
    }
    result.resize(out.result_slots.size(), region_term{.what = term_kind::LOST});
    for (const auto& term : result) { numbering.note(term); }
    out.is_apart = numbering.is_apart();
    const auto taken{[&](const region_term& term) {
        return std::ranges::any_of(
            out.regions, [&](const region_term& known) { return known.same_region(term); });
    }};
    // What a type hides has to come from an argument when no argument is of that type
    for (auto& term : result) {
        if (term.what == term_kind::HIDDEN && !taken(term)) { term = {}; }
    }

    mark_ending(m, fn.func, out);
    const auto receiver{written.params.empty() ? param_record{}
                                               : param_of(m, written.params.front())};
    // A `&self` is only read, whatever the `dyn` it is called on may do
    const bool reads_self{receiver.is_self &&
                          receiver.modifier == ast::type_modifier::modifier::REF};
    if (fn.required && receiver.is_self && !reads_self) { mark_generic_self(out); }
    for (usize i{0}; i < written.params.size(); ++i) {
        const auto& type{out.params[i].type};
        // So is each `&mut` given to a pack
        const bool pack{i < fn.bindings.size() && fn.bindings[i].pack_size};
        if (pack && std::ranges::any_of(out.params[i].slots, [](const region_slot& slot) {
                return slot.what == slot_kind::BORROW && slot.is_mutable;
            })) {
            out.params[i].mark(flags::PARAM_INVALIDATES);
        }
        const auto borrow{type ? type->get_data().as_opt<types::reference>() : stdx::none};
        const bool object{borrow && borrow->underlying.get_kind() == types::type_kind::DYN};
        if (type && !type->is_constant() && (i != 0 || !reads_self) &&
            (object || is_generic_mut(m, param_of(m, written.params[i])))) {
            out.params[i].mark(flags::PARAM_INVALIDATES);
        }
    }
    record_reader head{m, m.data_of(fn.func).pl.extra};
    head.skip_body().skip_body().skip_body().skip_u32().skip_u32();
    out.is_disjoint = lists_attribute(m, head.body_field(), ast::attribute_kind::DISJOINT);

    // What an unwritten result borrows from: the receiver, else every argument that borrows
    const bool has_self{!written.params.empty() && param_of(m, written.params.front()).is_self};
    // A result doesn't borrow the memory of a slice that the call frees
    const auto frees{[](const signature_regions::parameter& param) {
        return param.ends_contents && !param.invalidates && param.type &&
               param.type->get_kind() == types::type_kind::SLICE;
    }};
    const auto borrowed_from{[&](bool is_mutable) {
        std::vector<u32> from;
        const auto       take{[&](const signature_regions::parameter& param) {
            for (usize i{frees(param) ? 1UZ : 0UZ}; i < param.slots.size(); ++i) {
                const auto region{param.regions[i]};
                if (out.regions[region].what == term_kind::HELD) { continue; }
                // A trait object that names no region is borrowed from as its reference is
                if (param.slots[i].what == slot_kind::OBJECT && i > 0 &&
                    region == param.regions[i - 1]) {
                    continue;
                }
                // Nothing written through is reached through what can only be read
                const bool read_only{param.slots[i].what == slot_kind::BORROW &&
                                     !param.slots[i].is_mutable};
                if (is_mutable && read_only) { continue; }
                if (!std::ranges::contains(from, region)) { from.emplace_back(region); }
                if (has_self && &param == &out.params.front() &&
                    param.slots.front().what == slot_kind::BORROW) {
                    return;
                }
            }
        }};
        if (has_self) { take(out.params.front()); }
        if (!from.empty() || (has_self && !out.params.front().slots.empty())) { return from; }
        for (const auto& param : out.params) { take(param); }
        return from;
    }};
    const auto everything{[&] {
        std::vector<u32> all;
        for (const auto& param : out.params) {
            for (const auto region : param.regions) {
                if (!std::ranges::contains(all, region)) { all.emplace_back(region); }
            }
        }
        return all;
    }};
    // An associated type may borrow what `self` holds, but not the borrow of `self` this call takes
    const auto held_by_arguments{[&] {
        std::vector<u32> all;
        for (const auto& param : out.params) {
            const bool receiver{has_self && &param == &out.params.front() &&
                                param.slots.size() > 1 &&
                                param.slots.front().what == slot_kind::BORROW};
            for (usize s{receiver ? 1UZ : 0UZ}; s < param.regions.size(); ++s) {
                if (!std::ranges::contains(all, param.regions[s])) {
                    all.emplace_back(param.regions[s]);
                }
            }
        }
        return all;
    }};
    // What a value owns came from an allocator, from what owns some already, or was handed over
    const auto taken_from{[&](usize result_slot) {
        const auto       wanted{parts_holding(ret, result_slot)};
        const auto       fits{[&](const signature_regions::parameter& param, usize s) {
            return param.type &&
                   std::ranges::any_of(parts_holding(*param.type, s), [&](const auto& part) {
                       return std::ranges::any_of(wanted, [&](const auto& other) {
                           return part.second == other.second &&
                                  types::is_same_unqualified(*part.first, *other.first);
                       });
                   });
        }};
        std::vector<u32> from;
        for (const auto& param : out.params) {
            for (usize s{0}; s < param.slots.size(); ++s) {
                const auto& slot{param.slots[s]};
                const bool  handed{s == 0 && slot.is_mutable && !frees(param) && param.type &&
                                   param.type->get_kind() == types::type_kind::SLICE};
                const bool  held{out.regions[param.regions[s]].what == term_kind::HELD &&
                                 !fits(param, s)};
                if (!handed && !slot.allocates && (slot.what != slot_kind::ORIGIN || held)) {
                    continue;
                }
                if (!std::ranges::contains(from, param.regions[s])) {
                    from.emplace_back(param.regions[s]);
                }
            }
        }
        return from;
    }};
    // Whether a `@TypeOf(...)` only names a parameter
    const auto names_param{[&](const region_term& term) {
        if (!term.at || m.tag_of(*term.at) != tag::type_of) { return false; }
        record_reader rec{m, m.data_of(*term.at).pl.extra};
        if (rec.count() != 1) { return false; }
        const auto operand{yielded(m, rec.body_field())};
        const auto inst{operand ? as_inst(*operand) : stdx::none};
        return inst && std::ranges::contains(written.params, *inst);
    }};
    // A computed type that some argument has or reaches too borrows what that argument does
    const auto computed{[&](const region_term& term, usize result_slot) {
        const auto& slot{out.result_slots[result_slot]};
        std::vector<std::vector<std::pair<gsl::not_null<const types::type*>, usize>>> held;
        std::vector<u32>                                                              regions;
        for (usize i{0}, at{0}; i < out.params.size() && at < fn.params.size(); ++i) {
            const bool runtime{i >= fn.bindings.size() || fn.bindings[i].has_slot};
            if (!runtime) { continue; }
            const bool packed{i < fn.bindings.size() && fn.bindings[i].pack_size};
            usize      left{packed ? *fn.bindings[i].pack_size : 1};
            // The values of a pack follow one another
            for (usize region{0}; left > 0 && at < fn.params.size(); --left) {
                const auto& type{*fn.params[at++]};
                const auto  count{slot_count(type)};
                for (usize s{0}; s < count && region < out.params[i].regions.size(); ++s) {
                    if (s == 0 && frees(out.params[i])) {
                        ++region;
                        continue;
                    }
                    held.emplace_back(parts_holding(type, s));
                    regions.emplace_back(out.params[i].regions[region++]);
                }
            }
        }

        // What an expression makes may borrow from every argument it reads
        std::vector<u32> read;
        if (term.at) {
            for (const auto i : params_read(m, *term.at, written.params)) {
                const auto& given{out.params[i].regions};
                for (usize s{frees(out.params[i]) ? 1UZ : 0UZ}; s < given.size(); ++s) {
                    if (!std::ranges::contains(read, given[s])) { read.emplace_back(given[s]); }
                }
            }
        }

        const bool owns{slot.what == slot_kind::ORIGIN && !fn.infers};
        // A type made from others may still be told by the largest part they share
        const bool made{term.at && m.tag_of(*term.at) != tag::type_of};
        if (!read.empty() && !names_param(term) && !made && !owns) { return read; }
        // A type of an impl's own, such as an iterator's item, can't name the borrow of `self`
        const bool of_impl{fn.impl && fn.impl->interface};
        // Nor can one that another type has, as the `I.Item` of an iterator over an `I`
        const bool of_other{term.at && is_item(m, *term.at)};
        if ((of_impl || of_other) && has_self && !owns && !fn.infers) {
            return held_by_arguments();
        }
        // The largest part they share says the most
        if (term.type) {
            for (const auto& [part, index] : parts_holding(*term.type, term.index)) {
                std::vector<u32> alike;
                for (usize i{0}; i < held.size(); ++i) {
                    if (!read.empty() && !owns && !std::ranges::contains(read, regions[i])) {
                        continue;
                    }
                    if (std::ranges::any_of(held[i], [&](const auto& other) {
                            return index == other.second &&
                                   types::is_same_unqualified(*part, *other.first);
                        })) {
                        alike.emplace_back(regions[i]);
                    }
                }
                if (!alike.empty()) { return alike; }
            }
        }
        if (owns) { return taken_from(result_slot); }
        if (!read.empty()) { return read; }
        // Otherwise nothing was written for it
        if (!fn.infers && slot.what != slot_kind::ERASED) { return borrowed_from(slot.is_mutable); }
        return everything();
    }};
    // `@TypeOf(a)` is of any argument of that type, as what picks one of two gives
    const auto written_as{yielded(m, written.ret)};
    const auto read_by{written_as ? as_inst(*written_as) : stdx::none};
    const auto of_types{read_by ? params_read(m, *read_by, written.params) : std::vector<usize>{}};
    const auto own_regions{m.regions_declared_by(fn.func)};
    const auto add_alike{[&](usize result_slot, bool any) {
        auto& from{out.result.back()};
        for (const auto& [part, index] : parts_holding(ret, result_slot)) {
            for (usize p{0}; p < out.params.size(); ++p) {
                const auto& param{out.params[p]};
                // Memory that the call frees isn't what it gives back
                if (param.type && index < param.regions.size() && !frees(param) &&
                    (any || std::ranges::contains(of_types, p)) &&
                    types::is_same_unqualified(*param.type, *part) &&
                    !std::ranges::contains(from, param.regions[index])) {
                    from.emplace_back(param.regions[index]);
                }
            }
        }
    }};
    // Whether an argument has what `iface` makes a value of, as `From(S)` does of an `S`
    const auto says_source{[&](const types::type& iface) {
        return std::ranges::any_of(makes_self_from(iface), [&](const auto source) {
            return std::ranges::any_of(out.params, [&](const signature_regions::parameter& param) {
                for (usize s{0}; param.type && s < param.regions.size(); ++s) {
                    if (std::ranges::any_of(parts_holding(*param.type, s), [&](const auto& part) {
                            return types::is_same_unqualified(*part.first, *source);
                        })) {
                        return true;
                    }
                }
                return false;
            });
        });
    }};
    // Whether what a type parameter holds, which no argument has, may be from what they hold
    const auto from_arguments{[&](const region_term& term) {
        if (fn.required || fn.any_self) { return true; }
        const bool of_impl{fn.impl && fn.impl->interface};
        if (term.outer) { return has_self || of_impl; }
        // A function can make a value of its own `T` only by what a bound says of it
        const bool own{term.origin && std::ranges::contains(written.params, term.origin->param)};
        for (auto scope{fn.bounds}; own && scope && term.type; scope = scope->outer) {
            if (std::ranges::any_of(scope->bounds, [&](const held_bound& held) {
                    return types::is_same_unqualified(*held.subject, *term.type) &&
                           !says_source(types::bound_interface(*held.iface));
                })) {
                return true;
            }
        }
        return false;
    }};
    for (usize i{0}; i < result.size(); ++i) {
        const auto& slot{out.result_slots[i]};
        if (result[i].follows && i > 0) {
            out.result.emplace_back(out.result.back());
            continue;
        }
        if (result[i].param) {
            out.result.emplace_back(std::vector{numbering.number(result[i])});
            add_alike(i, true);
            continue;
        }
        // The object an owner holds came from an allocator with the owner, but doesn't borrow it
        const bool owned{(slot.what == slot_kind::OBJECT || slot.what == slot_kind::ERASED) &&
                         i > 0 && out.result_slots[i - 1].what == slot_kind::ORIGIN};
        // One made here holds what it is made of, whose type nothing says any more
        const bool made{owned && !has_self && result[i].what == term_kind::HELD &&
                        !taken(result[i])};
        out.result.emplace_back(
            result[i].what == term_kind::LOST ? computed(result[i], i)
            : made                            ? everything()
            : result[i].what == term_kind::HELD && !taken(result[i]) &&
                    slot.what == slot_kind::ORIGIN && !taken_from(i).empty()
                ? taken_from(i)
            : result[i].what == term_kind::HELD && !taken(result[i]) && from_arguments(result[i])
                ? slot.what == slot_kind::ORIGIN ? taken_from(i) : held_by_arguments()
            : result[i].what == term_kind::ORIGIN ? taken_from(i)
            : result[i].what == term_kind::UNWRITTEN
                ? slot.what == slot_kind::ERASED ? everything() : borrowed_from(slot.is_mutable)
                : std::vector{numbering.number(result[i])});
        // One the signature names is that one alone
        const bool named{result[i].what == term_kind::STATIC ||
                         (result[i].what == term_kind::DECLARED && own_regions &&
                          result[i].scope == *own_regions)};
        if (!named) { add_alike(i, false); }
        if (!made && (!owned || result[i].what != term_kind::UNWRITTEN)) { continue; }
        std::erase_if(out.result.back(), [&](u32 region) {
            return std::ranges::all_of(out.params, [&](const signature_regions::parameter& param) {
                for (usize s{0}; s < param.slots.size(); ++s) {
                    const bool source{param.slots[s].allocates ||
                                      param.slots[s].what == slot_kind::ORIGIN};
                    if (param.regions[s] == region && !source) { return false; }
                }
                return true;
            });
        });
    }

    // With `T: From(S)` a `T` may borrow what an `S` does, as only the caller knows whether it will
    const auto named_by{[&](const held_bound& held) {
        std::vector<uir::region_ref> named;
        const auto                   bound{yielded(m, held.written)};
        const auto                   call{bound ? as_inst(*bound) : stdx::none};
        if (!call) { return named; }
        uir::each_operand(
            m,
            *call,
            [&](ref arg) {
                const auto inst{as_inst(arg)};
                if (!inst) { return; }
                const auto regions{m.regions_named_by(*inst)};
                named.insert(named.end(), regions.begin(), regions.end());
            },
            [](auto) {});
        return named;
    }};
    // An impl for any `T` makes one from what it is given just as well
    const auto made_by{[&](usize                            i,
                           const types::type&               iface,
                           gsl::span<const uir::region_ref> named) {
        const auto of_memory{[](const region_slot& slot) {
            return slot.allocates || slot.what == slot_kind::ORIGIN;
        }};
        for (const auto source : makes_self_from(iface)) {
            for (const auto& param : out.params) {
                for (usize p{0}; param.type && p < param.regions.size(); ++p) {
                    const auto parts{parts_holding(*param.type, p)};
                    const bool of_source{std::ranges::any_of(parts, [&](const auto& part) {
                        return types::is_same_unqualified(*part.first, *source);
                    })};
                    // A region the bound names picks the arguments that name it
                    const bool said{named.empty() ||
                                    std::ranges::any_of(named, [&](const auto& of) {
                                        return out.regions[param.regions[p]].same_region(
                                            term_of(*fn.owner, of));
                                    })};
                    // Memory it was made with came from an allocator, never from what is copied
                    const bool alike{of_memory(out.result_slots[i]) == of_memory(param.slots[p])};
                    if (of_source && said && alike &&
                        !std::ranges::contains(out.result[i], param.regions[p])) {
                        out.result[i].emplace_back(param.regions[p]);
                    }
                }
            }
        }
    }};
    for (usize i{0}; i < result.size(); ++i) {
        if (result[i].what != term_kind::HELD || !result[i].type) { continue; }
        if (fn.impl && fn.impl->interface &&
            types::is_same_unqualified(*fn.impl->target, *result[i].type)) {
            made_by(i, types::bound_interface(*fn.impl->interface), {});
        }
        for (auto scope{fn.bounds}; scope; scope = scope->outer) {
            for (const auto& held : scope->bounds) {
                if (!types::is_same_unqualified(*held.subject, *result[i].type)) { continue; }
                made_by(i, types::bound_interface(*held.iface), named_by(held));
            }
        }
    }

    // `: impl (I + 'a)` says what a result whose type the body decides may borrow
    const auto own_needs{m.region_requirements_of(fn.func)};
    if (fn.infers && own_needs && !own_needs->result.empty()) {
        std::vector<u32> said;
        for (const auto& region : own_needs->result) {
            said.emplace_back(numbering.number(term_of(*fn.owner, region)));
        }
        for (usize i{0}; i < result.size(); ++i) {
            result[i]     = term_of(*fn.owner, own_needs->result.front());
            out.result[i] = said;
        }
    }
    out.result_terms = std::move(result);

    // `'b: 'a`, and through it whatever `'a` outlives
    out.outlives.resize(out.regions.size());

    // What a borrow reaches is there for at least as long as the borrow
    for (const auto& param : out.params) {
        for (usize s{0}; s < param.slots.size(); ++s) {
            for (usize i{s + 1}; i <= s + param.slots[s].reaches; ++i) {
                if (param.regions[i] == param.regions[s]) { continue; }
                out.outlives[param.regions[i]].emplace_back(param.regions[s]);
            }
        }
    }
    // One type parameter may be made of another, as an iterator's `&T` is, and holds what that does
    const auto parts_of{[&](u32 region) {
        const auto& term{out.regions[region]};
        // An `auto` parameter is as much a type parameter, though none names it
        const bool of_any{term.what == term_kind::HELD || term.what == term_kind::LOST};
        return of_any && term.type ? parts_holding(*term.type, term.index)
                                   : decltype(parts_holding(ret, 0)){};
    }};
    for (u32 from{0}; from < out.regions.size(); ++from) {
        const auto held{parts_of(from)};
        if (held.empty()) { continue; }
        for (u32 to{0}; to < out.regions.size(); ++to) {
            const auto theirs{from == to ? decltype(held){} : parts_of(to)};
            // Two of one type are apart, but `Elem(@TypeOf(xs))` is written as the type of another
            const bool computed_from{std::ranges::any_of(std::array{from, to}, [&](u32 at) {
                return out.regions[at].what == term_kind::LOST && out.regions[at].at;
            })};
            const bool same{!theirs.empty() && !computed_from &&
                            types::is_same_unqualified(*held.front().first, *theirs.front().first)};
            const bool alike{!same && std::ranges::any_of(theirs, [&](const auto& part) {
                return std::ranges::any_of(held, [&](const auto& mine) {
                    return mine.second == part.second &&
                           types::is_same_unqualified(*mine.first, *part.first);
                });
            })};
            if (alike) { out.outlives[from].emplace_back(to); }
        }
    }

    // What a function given gives may own memory from what the function captured
    for (usize i{0}; i < out.params.size() && i < param_terms.size(); ++i) {
        const auto& given{out.params[i]};
        if (!given.type) { continue; }
        const auto body{c_.closure_body(*given.type)};
        const auto plain{given.type->get_data().as_opt<types::function>()};
        if (!body && !plain) { continue; }
        const types::type&       gives{body ? *body->return_type : plain->return_type};
        const auto               slots{slots_of(gives)};
        std::vector<region_term> terms;
        hold(gives, terms);
        for (usize s{0}; s < slots.size(); ++s) {
            for (usize known{0}; known < out.regions.size(); ++known) {
                if (!out.regions[known].same_region(terms[s])) { continue; }
                for (const auto region : given.regions) {
                    out.outlives[region].emplace_back(static_cast<u32>(known));
                }
            }
        }
    }

    // A value given away takes what it owns along, wherever the call may put it
    for (const auto& given : out.params) {
        const bool lent{!given.slots.empty() && given.slots.front().what == slot_kind::BORROW};
        for (usize s{0}; !lent && s < given.slots.size(); ++s) {
            // One of a type parameter's goes only where that parameter's do
            if (given.slots[s].what != slot_kind::ORIGIN ||
                out.regions[given.regions[s]].what == term_kind::HELD) {
                continue;
            }
            for (const auto& into : out.params) {
                if (into.slots.empty() || into.slots.front().what != slot_kind::BORROW ||
                    !into.slots.front().is_mutable) {
                    continue;
                }
                // Into the very part it has the type of, where there is one
                const auto         fits{[&](usize k) {
                    if (!given.type || !into.type) { return false; }
                    const auto parts{parts_holding(*given.type, s)};
                    return std::ranges::any_of(parts_holding(*into.type, k), [&](const auto& at) {
                        return std::ranges::any_of(parts, [&](const auto& part) {
                            return at.second == part.second &&
                                   types::is_same_unqualified(*at.first, *part.first);
                        });
                    });
                }};
                std::vector<usize> owners;
                for (usize k{1}; k < into.slots.size(); ++k) {
                    if (into.slots[k].what == slot_kind::ORIGIN) { owners.emplace_back(k); }
                }
                const bool exact{std::ranges::any_of(owners, fits)};
                for (const auto k : owners) {
                    if (into.regions[k] == given.regions[s] || (exact && !fits(k))) { continue; }
                    out.outlives[given.regions[s]].emplace_back(into.regions[k]);
                }
            }
        }
    }
    const auto number_of{[&](const region_term& term) {
        return static_cast<usize>(
            std::ranges::find_if(out.regions,
                                 [&](const auto& known) { return known.same_region(term); }) -
            out.regions.begin());
    }};
    // Where the memory `self` owns came from
    const auto owned_by_self{[&] {
        std::vector<u32> from;
        if (!has_self || out.params.empty()) { return from; }
        const auto& own{out.params.front()};
        for (usize s{0}; s < own.slots.size(); ++s) {
            if (own.slots[s].what == slot_kind::ORIGIN &&
                out.regions[own.regions[s]].what != term_kind::HELD) {
                from.emplace_back(own.regions[s]);
            }
        }
        return from;
    }};
    const auto outlive{[&](const unit& u, usize from, const uir::region_ref& shorter) {
        if (from >= out.regions.size()) { return; }
        // `'r: 'self` is for memory that `self` is to own
        if (shorter.kind == uir::region_kind::SELF) {
            for (const auto region : owned_by_self()) { out.outlives[from].emplace_back(region); }
            return;
        }
        // A bound may be all that names it
        const auto to{numbering.number(term_of(u, shorter))};
        out.outlives.resize(out.regions.size());
        if (to != from) { out.outlives[from].emplace_back(to); }
    }};
    const auto bound{
        [&](const unit& u, const uir::region_ref& longer, const uir::region_ref& shorter) {
            if (longer.kind == uir::region_kind::SELF) {
                for (const auto region : owned_by_self()) { outlive(u, region, shorter); }
                return;
            }
            const auto from{numbering.number(term_of(u, longer))};
            out.outlives.resize(out.regions.size());
            outlive(u, from, shorter);
        }};
    // The regions of all that a `type` borrows wherever the signature holds one
    const auto held_by_type{[&](ip::index type) {
        std::vector<u32> held;
        if (!c_.constants().is_type(type)) { return held; }
        std::vector<region_term> terms;
        hold(c_.constants().type_at(type), terms);
        // It may be each of several parameters bound to that type
        for (const auto& term : terms) {
            for (usize at{0}; at < out.regions.size(); ++at) {
                if (out.regions[at].same_region(term)) { held.emplace_back(static_cast<u32>(at)); }
            }
        }
        return held;
    }};
    // `where T: 'a`, or `@TypeOf(x)` for what an argument borrows
    const auto subject_of{[&](const module_t& in_module, const uir::type_bound& type) {
        std::vector<u32> subject;
        const auto       add{[&](const std::vector<u32>& more) {
            for (const auto region : more) {
                if (!std::ranges::contains(subject, region)) { subject.emplace_back(region); }
            }
        }};
        if (!type.subject) {
            const auto place{type.param + (has_self ? 1UZ : 0UZ)};
            if (place < out.params.size()) { add(out.params[place].regions); }
            return subject;
        }
        for (const auto inst : in_module.body(type.subject)) {
            for (const auto i : params_read(in_module, inst, written.params)) {
                const bool known{i < fn.bindings.size() && fn.bindings[i].value};
                add(known ? held_by_type(*fn.bindings[i].value) : out.params[i].regions);
            }
            if (in_module.tag_of(inst) != tag::capture) { continue; }
            const auto slot{in_module.data_of(inst).un.aux};
            if (slot < fn.captures.size()) { add(held_by_type(fn.captures[slot])); }
        }
        return subject;
    }};
    const auto add_requirements{[&](const unit& u, inst_id of) {
        const auto needs{u.uir->region_requirements_of(of)};
        if (!needs) { return; }
        for (const auto& [subject, outlived] : needs->regions) { bound(u, subject, outlived); }
        for (const auto& type : needs->types) {
            for (const auto region : subject_of(*u.uir, type)) {
                outlive(u, region, type.outlives);
            }
        }
    }};
    const auto add_scope{[&](const unit& u, stdx::option<uir::region_scope_id> scope) {
        if (!scope) { return; }
        const auto& list{u.uir->region_scope_at(*scope)};
        for (u32 i{0}; i < list.declared.size(); ++i) {
            const uir::region_ref longer{
                .kind = uir::region_kind::DECLARED, .scope = *scope, .index = i};
            for (const auto& shorter : list.declared[i].bounds) { bound(u, longer, shorter); }
        }
    }};
    add_scope(*fn.owner, m.regions_declared_by(fn.func));
    add_requirements(*fn.owner, fn.func);
    if (const auto needs{m.region_requirements_of(fn.func)}) {
        for (const auto& [subject, outlived] : needs->regions) {
            const auto longer{number_of(term_of(*fn.owner, subject))};
            const auto shorter{number_of(term_of(*fn.owner, outlived))};
            if (longer >= out.regions.size() || shorter >= out.regions.size()) { continue; }
            out.kept.emplace_back(static_cast<u32>(longer), static_cast<u32>(shorter));
        }
        // `where T: 't` over a region of the method's own type, or over what `self` keeps
        for (const auto& type : needs->types) {
            const auto& by{type.outlives};
            if (by.kind == uir::region_kind::SELF) {
                out.stores_in_self = has_self;
                continue;
            }
            const auto own{self ? scope_of(*self) : stdx::none};
            if (by.kind != uir::region_kind::DECLARED || !own || *own != by.scope) { continue; }
            const auto shorter{number_of(term_of(*fn.owner, by))};
            // `where @TypeOf(f): 'a` is only of what the call is given
            const auto subject{type.subject ? yielded(m, m.body(type.subject)) : stdx::none};
            const auto named{subject ? as_inst(*subject) : stdx::none};
            if (!named || m.tag_of(*named) == tag::type_of) { continue; }
            for (const auto region : subject_of(m, type)) {
                out.kept.emplace_back(region, static_cast<u32>(shorter));
            }
        }
    }
    if (self) { add_scope(*self->owner, scope_of(*self)); }
    // `where T: 'a` on the constructor that made the type of `self`
    if (self && self->creator) {
        const auto& made{*self->creator};
        const auto& u{*made.owner};
        const auto  needs{u.uir->region_requirements_of(made.func)};
        const auto  params{func_of(*u.uir, made.func).params};
        for (const auto& type : needs ? gsl::span<const uir::type_bound>{needs->types}
                                      : gsl::span<const uir::type_bound>{}) {
            for (const auto inst : u.uir->body(type.subject)) {
                for (const auto i : params_read(*u.uir, inst, params)) {
                    if (i >= made.bindings.size() || !made.bindings[i].value) { continue; }
                    for (const auto region : held_by_type(*made.bindings[i].value)) {
                        outlive(u, region, type.outlives);
                    }
                }
            }
        }
    }
    // `where T: 'a` on the constructor of a type is so of each one that an argument holds, too
    for (const auto& param : out.params) {
        for (usize s{0}; param.type && s < param.slots.size(); ++s) {
            for (const auto& [part, index] : parts_holding(*param.type, s)) {
                const auto n{c_.nominal_of(*part)};
                if (!n || !n->creator || n.raw() == self.raw()) { continue; }
                for (const auto& shorter : outlived_in(*n, index)) {
                    // The slots of a part are one after the other, its own ones first
                    const auto to{s - index + shorter};
                    if (to != s && to < param.regions.size()) {
                        out.outlives[param.regions[s]].emplace_back(param.regions[to]);
                    }
                }
            }
        }
    }
    if (fn.impl) {
        const auto& entry{*fn.impl->entry};
        const auto& u{*entry.owner};
        add_scope(u, u.uir->regions_declared_by(entry.inst));
        if (const auto needs{u.uir->region_requirements_of(entry.inst)}) {
            for (const auto& [subject, outlived] : needs->regions) { bound(u, subject, outlived); }
            record_reader rec{*u.uir, u.uir->data_of(entry.inst).pl.extra};
            const auto    params{params_of(*u.uir, rec.body_field())};
            for (const auto& type : needs->types) {
                for (const auto inst : u.uir->body(type.subject)) {
                    for (const auto i : params_read(*u.uir, inst, params)) {
                        if (i >= fn.impl->params.size()) { continue; }
                        for (const auto region : held_by_type(fn.impl->params[i])) {
                            outlive(u, region, type.outlives);
                        }
                    }
                }
            }
        }
    }
    for (bool grew{true}; grew;) {
        grew = false;
        for (auto& reached : out.outlives) {
            for (usize i{0}; i < reached.size(); ++i) {
                for (const auto further : out.outlives[reached[i]]) {
                    if (std::ranges::contains(reached, further)) { continue; }
                    reached.emplace_back(further);
                    grew = true;
                }
            }
        }
    }
    return out;
}

auto region_slots::outlived_in(const nominal& n, usize slot) -> std::vector<usize> {
    std::vector<usize> out;
    const auto&        made{*n.creator};
    const auto&        m{*made.owner->uir};
    const auto         needs{m.region_requirements_of(made.func)};
    const auto         scope{scope_of(n)};
    if (!needs || needs->types.empty() || !scope) { return out; }

    // Which parameter of the constructor was given the type `slot` is of, past its own regions
    auto                first{own_count(n)};
    stdx::option<usize> held;
    stdx::option<usize> element; // of a pack
    const auto          look_in{[&](usize param, ip::index value, stdx::option<usize> of) {
        if (!c_.constants().is_type(value)) { return; }
        const auto count{slots_of(c_.constants().type_at(value)).size()};
        if (slot >= first && slot < first + count) {
            held    = param;
            element = of;
        }
        first += count;
    }};
    for (usize i{0}; i < made.bindings.size(); ++i) {
        if (made.bindings[i].value) { look_in(i, *made.bindings[i].value, stdx::none); }
        usize at{0};
        for (const auto value : made.bindings[i].pack_values) { look_in(i, value, at++); }
    }
    if (!held) { return out; }

    const auto params{func_of(m, made.func).params};
    const auto own{own_terms(n)};
    for (const auto& type : needs->types) {
        if (type.outlives.kind != uir::region_kind::DECLARED || type.outlives.scope != *scope) {
            continue;
        }
        const bool said{std::ranges::any_of(m.body(type.subject), [&](inst_id inst) {
            return std::ranges::contains(params_read(m, inst, params), *held);
        })};
        // `where Ts[0]: 'r` is of that element alone
        const auto subject{yielded(m, m.body(type.subject))};
        const auto picked{subject ? as_inst(*subject) : stdx::none};
        const auto index{picked && m.tag_of(*picked) == tag::elem_val
                             ? as_inst(m.data_of(*picked).bin.rhs)
                             : stdx::none};
        const bool literal{index && m.tag_of(*index) == tag::int_value};
        if (element && literal && m.data_of(*index).int_value != *element) { continue; }
        const auto term{term_of(*made.owner, type.outlives)};
        for (usize i{0}; said && i < own.size(); ++i) {
            if (own[i].same_region(term)) { out.emplace_back(i); }
        }
    }
    return out;
}

auto region_slots::lent_per_call(const instance&                                    fn,
                                 inst_id                                            param,
                                 gsl::span<const gsl::not_null<const types::type*>> takes,
                                 bool named_only) -> std::vector<lent_argument> {
    std::vector<lent_argument> out;
    const auto&                m{*fn.owner->uir};
    const auto                 written{func_of(m, fn.func)};
    const auto                 at{std::ranges::find(written.params, param)};
    if (at == written.params.end()) { return out; }
    const bool has_self{param_of(m, written.params.front()).is_self};
    const auto place{static_cast<usize>(at - written.params.begin()) - (has_self ? 1 : 0)};

    record_reader rec{m, m.data_of(fn.func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32().skip_u32().skip_body();
    for (const auto& bound : impl_bounds_of(rec)) {
        if (bound.param != place) { continue; }
        for (const auto iface : bound.interfaces) {
            const auto callable{as_inst(iface)};
            const auto scope{callable ? m.regions_declared_by(*callable) : stdx::none};
            if (!callable || m.tag_of(*callable) != tag::fn_type) { continue; }
            // Its result comes after its parameters
            stdx::option<ref> gives;
            uir::each_operand(m, *callable, [&](ref r) { gives = r; }, [](auto) {});
            const auto given_back{regions_in(m, gives)};
            const auto params{record_reader{m, m.data_of(*callable).pl.extra}.refs_field()};
            for (usize i{0}; i < params.size() && i < takes.size(); ++i) {
                std::vector<region_term> terms;
                read({.u = fn.owner}, params[i], *takes[i], terms);
                const auto    slots{slots_of(*takes[i])};
                lent_argument lent{.place = i, .slots = {}};
                for (u32 s{0}; s < terms.size() && s < slots.size(); ++s) {
                    const bool own{terms[s].what == term_kind::DECLARED && scope &&
                                   terms[s].scope == *scope};
                    const bool unnamed{terms[s].what == term_kind::UNWRITTEN};
                    if (!own && !unnamed) { continue; }
                    // One left out is each call's own too, and a result naming none may borrow it
                    const bool returned{
                        own ? std::ranges::any_of(
                                  given_back,
                                  [&](const auto& region) {
                                      return term_of(*fn.owner, region).same_region(terms[s]);
                                  })
                            : given_back.empty()};
                    if (!(named_only && returned)) { lent.slots.emplace_back(s); }
                }
                if (!lent.slots.empty()) { out.emplace_back(std::move(lent)); }
            }
        }
    }
    return out;
}

auto region_slots::check_later(given_function given) -> void {
    c_.given_functions_.emplace_back(std::move(given));
}

auto region_slots::check_given_functions() -> void {
    for (const auto& [owner, at, given, lent, outside] : std::exchange(c_.given_functions_, {})) {
        const auto takes{known_signature(*given)};
        if (!takes || (given->is_literal && !given->borrows)) { continue; }
        const auto borrows_from{[&](const lent_argument& arg, u32 region) {
            return arg.place < takes->params.size() &&
                   std::ranges::any_of(
                       arg.slots,
                       [&](u32 slot) {
                           const auto& regions{takes->params[arg.place].regions};
                           return slot < regions.size() && regions[slot] == region;
                       });
        }};
        // A function with a name does what its signature says it may
        const auto  may_keep{[&](const lent_argument& arg) {
            for (usize i{0}; i < takes->params.size(); ++i) {
                const auto& into{takes->params[i]};
                if (i == arg.place || into.slots.empty() ||
                    into.slots.front().what != slot_kind::BORROW ||
                    !into.slots.front().is_mutable) {
                    continue;
                }
                for (usize s{1}; s < into.regions.size(); ++s) {
                    for (const auto slot : arg.slots) {
                        const auto& regions{takes->params[arg.place].regions};
                        if (slot < regions.size() && takes->flows(regions[slot], into.regions[s])) {
                            return true;
                        }
                    }
                }
            }
            return false;
        }};
        const auto& returned{given->is_literal ? given->borrows->returned : takes->result};
        for (const auto& arg : lent) {
            const auto place{arg.place};
            if (place >= takes->params.size()) { continue; }
            const bool kept{given->is_literal
                                ? std::ranges::any_of(given->borrows->kept,
                                                      [&](const auto& entry) {
                                                          return borrows_from(arg, entry.second);
                                                      })
                                : may_keep(arg)};
            const auto out_of{std::ranges::find(outside, place, &lent_argument::place)};
            const bool leaves{out_of != outside.end() &&
                              std::ranges::any_of(returned, [&](const auto& slot) {
                                  return std::ranges::any_of(slot, [&](u32 region) {
                                      return borrows_from(*out_of, region);
                                  });
                              })};
            if (!kept && !leaves) { continue; }
            const auto&   m{*given->owner->uir};
            record_reader param{m, m.data_of(takes->params[place].inst).pl.extra};
            const auto    name{param.str_field()};
            c_.report_borrow(
                *owner,
                at,
                sema::error::BORROW_OUTLIVED,
                kept ? fmt::format("This function keeps what `{0}` borrows in something it "
                                   "captured, and `{0}` is only lent to it for one call",
                                   name)
                     : fmt::format("This function gives back what `{0}` borrows, and `{0}` is only "
                                   "lent to it for one call",
                                   name));
            break;
        }
    }
}

auto region_slots::makes_self_from(const types::type& iface)
    -> std::vector<gsl::not_null<const types::type*>> {
    std::vector<gsl::not_null<const types::type*>> from;
    const auto                                     n{c_.nominal_of(iface)};
    if (!n) { return from; }
    const auto& m{*n->owner->uir};
    for (const auto& method : comp::dyn{c_}.interface_methods(*n)) {
        const auto written{func_of(m, method.func)};
        const bool makes_self{std::ranges::any_of(written.ret, [&](inst_id inst) {
            return m.tag_of(inst) == tag::builtin &&
                   static_cast<syntax::builtin_t>(
                       record_reader{m, m.data_of(inst).pl.extra}.u32_field()) ==
                       syntax::builtin_t::THIS;
        })};
        if (!makes_self) { continue; }
        const auto before{c_.speculate()};
        for (const auto inst : written.params) {
            const auto param{param_of(m, inst)};
            if (param.is_self || param.type.empty()) { continue; }
            analyzer sig{c_, *n->owner};
            sig.enter(*n);
            const auto type{sig.signature_type(param.type, m.src_of(inst))};
            if (type) { from.emplace_back(type->get()); }
        }
        c_.abandon(before);
    }
    return from;
}

auto region_slots::unmet_requirement(const signature_regions& given,
                                     const signature_regions& required)
    -> stdx::option<region_misfit> {
    if (given.params.size() != required.params.size() ||
        given.result.size() != required.result.size()) {
        return stdx::none;
    }
    // Only what the requirement spells out can be gone against
    const auto spelled{[](const region_term& term) {
        return term.what != term_kind::LOST && term.what != term_kind::HELD &&
               term.what != term_kind::HIDDEN;
    }};
    const auto reaches{[](const signature_regions& sig, u32 region, gsl::span<const u32> wanted) {
        return std::ranges::any_of(wanted, [&](u32 to) { return sig.flows(region, to); });
    }};
    for (usize i{0}; i < given.params.size(); ++i) {
        const auto& mine{given.params[i].regions};
        const auto& theirs{required.params[i].regions};
        if (mine.size() != theirs.size()) { return stdx::none; }
        for (usize s{0}; s < mine.size(); ++s) {
            for (usize r{0}; r < given.result.size(); ++r) {
                if (given.result_terms[r].what == term_kind::LOST ||
                    !spelled(required.result_terms[r])) {
                    continue;
                }
                if (reaches(given, mine[s], given.result[r]) &&
                    !reaches(required, theirs[s], required.result[r])) {
                    return region_misfit{.param = i, .kept_by = stdx::none};
                }
            }
        }

        // What another argument the method may write to is said to keep
        for (usize k{0}; k < given.params.size(); ++k) {
            const auto& keeper{given.params[k]};
            const bool  writes{!keeper.slots.empty() &&
                               keeper.slots.front().what == slot_kind::BORROW &&
                               keeper.slots.front().is_mutable};
            if (k == i || !writes || keeper.regions.size() != required.params[k].regions.size()) {
                continue;
            }
            for (usize s{0}; s < mine.size(); ++s) {
                for (usize t{1}; t < keeper.regions.size(); ++t) {
                    const auto into{required.params[k].regions[t]};
                    if (spelled(required.regions[into]) && spelled(required.regions[theirs[s]]) &&
                        given.flows(mine[s], keeper.regions[t]) &&
                        !required.flows(theirs[s], into)) {
                        return region_misfit{.param = i, .kept_by = k};
                    }
                }
            }
        }
    }
    return stdx::none;
}

auto region_slots::site_of(const unit& u, const region_term& term)
    -> stdx::option<sema::region_site> {
    using site = sema::region_site::kind;
    if (term.what != term_kind::UNWRITTEN || !term.at || term.partial) { return stdx::none; }
    const auto& m{*u.uir};
    const auto& tree{u.source->ast};
    const auto& src{m.src_of(*term.at)};
    const auto  span{compilation::span_of(u, src)};
    switch (m.tag_of(*term.at)) {
    case tag::param:
    case tag::ref_of:
    case tag::ref_type:           return sema::region_site{site::BORROW, span};
    case tag::slice_type:
    case tag::slice_type_aligned: return sema::region_site{site::SLICE, span};
    case tag::fn_type:
    case tag::dyn_type:           return sema::region_site{site::OBJECT, span};
    case tag::call:
    case tag::field_call:         {
        const auto call{src.visit([&](const auto& id) -> stdx::option<const ast::call_expr&> {
            return tree.get_as_opt<ast::call_expr>(id);
        })};
        if (!call) { return stdx::none; }
        return sema::region_site{site::NAMED,
                                 {span.start, tree.end_location_of(ast::node_id{call->function})}};
    }
    default: return sema::region_site{site::NAMED, span};
    }
}

auto region_slots::fresh_region(const unit& u, inst_id inst, std::string_view first)
    -> std::string {
    const auto& m{*u.uir};
    const auto  span_of{[&](inst_id at) { return compilation::span_of(u, m.src_of(at)); }};
    const auto  own{span_of(inst)};

    // Nested lists see each other's names, so only those apart from this one don't matter
    std::vector<std::string_view> used;
    for (const auto& [owner, scope] : m.declared_regions()) {
        const auto other{span_of(owner)};
        if (other.end < own.start || own.end < other.start) { continue; }
        for (const auto& region : m.region_scope_at(scope).declared) {
            used.emplace_back(region.name);
        }
    }
    if (!std::ranges::contains(used, first)) { return std::string{first}; }
    for (char letter{'a'}; letter <= 'z'; ++letter) {
        const std::string_view name{&letter, 1};
        if (!std::ranges::contains(used, name)) { return std::string{name}; }
    }
    // Numbers never run out, as letters may
    std::string name;
    for (usize i{0}; name.empty() || std::ranges::contains(used, name); ++i) {
        name = fmt::format("{}{}", first, i);
    }
    return name;
}

auto region_slots::check_fields(const nominal& n) -> void {
    const auto t{n.synthesized ? tag::poison : n.owner->uir->tag_of(n.inst)};
    if (t != tag::struct_decl && t != tag::union_decl) { return; }
    const auto& u{*n.owner};
    const auto& tree{u.source->ast};
    // An `opaque { ... }` is declared like a struct, and has no fields
    const auto st{n.type->get_data().as_opt<types::struct_t>()};
    const auto un{n.type->get_data().as_opt<types::union_t>()};
    if (!st && !un) { return; }
    const auto names{st ? st->field_names : un->field_names};
    const auto fields{st ? st->fields : un->fields};

    // A constructor's own list holds the regions of the type it makes
    const auto list_of{[&](inst_id inst) {
        return u.uir->src_of(inst).visit([&](const auto& id) -> stdx::option<sema::region_list> {
            const auto start{tree.location_of(id)};
            if constexpr (std::same_as<std::remove_cvref_t<decltype(id)>, ast::node_id>) {
                if (const auto fn{tree.template get_as_opt<ast::function_expr>(id)}) {
                    return sema::region_list{fn->region_params, start, "fn"};
                }
            }
            if (const auto st{tree.template get_as_opt<ast::struct_expr>(id)}) {
                return sema::region_list{st->region_params, start, "struct"};
            }
            if (const auto un{tree.template get_as_opt<ast::union_expr>(id)}) {
                return sema::region_list{un->region_params, start, "union"};
            }
            return stdx::none;
        });
    }};
    const bool declares{u.uir->regions_declared_by(n.inst).has_value()};
    const bool made{n.creator && n.creator->owner.get() == n.owner.get() && !declares};
    const auto list{list_of(made ? n.creator->func : n.inst)};

    const bool drops{c_.ctx().drop_types.contains(n.type)};
    for (usize i{0}; i < names.size(); ++i) {
        // The slots of a type written in place are its own, which the field can't say more of
        const auto body{field_body(n, i)};
        const auto value{body ? yielded(*u.uir, *body) : stdx::none};
        const auto type{value ? as_inst(*value) : stdx::none};
        const auto declared{type ? u.uir->tag_of(*type) : tag::poison};
        const auto held{fields[i] ? fields[i]->get_data().as_opt<types::struct_t>() : stdx::none};
        const auto one_of{fields[i] ? fields[i]->get_data().as_opt<types::union_t>() : stdx::none};
        const auto inside{held ? held->fields : one_of ? one_of->fields : decltype(held->fields){}};
        const bool borrows{std::ranges::any_of(
            inside, [&](const auto& field) { return field && !slots_of(*field).empty(); })};
        if ((declared == tag::struct_decl || declared == tag::union_decl) && borrows) {
            c_.report_borrow(
                u,
                u.uir->src_of(*type),
                sema::error::MISSING_REGION,
                fmt::format("The type of field `{0}` is written in place and borrows, which `{0}` "
                            "can't say; declare the type on its own and give it a region here, as "
                            "in `{0}: T<'r>`",
                            names[i]),
                {});
            continue;
        }

        stdx::option<inst_id> last;
        for (const auto& term : field_terms(n, i)) {
            // Only the type itself could free what it says is its own
            if (term.what == term_kind::SELF && !drops) {
                DISCARD(c_.report(
                    u,
                    u.uir->src_of(n.inst),
                    sema::error::MISSING_DROP,
                    fmt::format("Field `{}` is memory the value owns, by its `'self`, and nothing "
                                "frees it; implement `std.Drop` for the type, hold a `std.Box`, or "
                                "hold a raw pointer if someone else frees it",
                                names[i])));
                break;
            }
            // One type's regions are all missing together
            if (term.what != term_kind::UNWRITTEN || !term.at || last == term.at) { continue; }
            last = term.at;
            std::vector<sema::region_site> sites;
            if (const auto site{site_of(u, term)}) { sites.emplace_back(*site); }
            // A region the type has already is the likely one
            std::vector<diagnostic_fix> fixes;
            const auto                  known{list && !list->declared.empty()};
            const auto name{known ? std::string{list->declared.front().region.name}
                                  : fresh_region(u, made ? n.creator->func : n.inst, "r")};
            // A callback is more often a plain function than one whose context the value owns
            const bool        callback{u.uir->tag_of(*term.at) == tag::fn_type ||
                                       fields[i]->get_kind() == types::type_kind::FUNCTION};
            const std::string other{callback ? "static" : "self"};
            for (const auto& [region, declared_in] :
                 {std::pair{name, known ? stdx::none : list},
                  std::pair{other, stdx::option<sema::region_list>{}}}) {
                if (sites.empty() || (!known && region != other && !list)) { continue; }
                // Only a type with a `drop` can own memory
                if (region == other && !callback && !drops) { continue; }
                if (auto fix{sema::name_region_fix(*u.source, sites, region, declared_in)}) {
                    fixes.emplace_back(std::move(*fix));
                }
            }
            c_.report_borrow(
                u,
                u.uir->src_of(*term.at),
                sema::error::MISSING_REGION,
                callback ? fmt::format("Field `{0}` holds what its function captured, and doesn't "
                                       "say what that borrows from; declare a region for it, as in "
                                       "`struct<'r> {{ {0}: dyn (Fn(): T + 'r) }}`, or name "
                                       "`'static` for one that borrows nothing",
                                       names[i])
                         : fmt::format("Field `{0}` borrows, and doesn't say from what; declare "
                                       "a region for it, as in `struct<'r> {{ {0}: &'r T }}`, or "
                                       "{1} for memory the value owns",
                                       names[i],
                                       drops ? "name `'self`" : "hold a `std.Box`"),
                {},
                std::move(fixes));
        }
    }
}

auto region_slots::apart_signature(const instance& fn) -> stdx::option<const signature_regions&> {
    // A `test`'s body has no signature
    const bool written{fn.linkage != gir::linkage::EXTERN && !fn.infers_return &&
                       fn.owner->uir->tag_of(fn.func) == tag::func};
    if (!written) { return stdx::none; }
    auto& all{c_.apart_signatures_};
    if (const auto found{all.find(&fn)}; found != all.end()) {
        return found->second ? stdx::option<const signature_regions&>{*found->second} : stdx::none;
    }
    auto       read{signature_of(fn, true)};
    const auto kept{read.is_apart ? c_.arena().make<signature_regions>(std::move(read)) : nullptr};
    all.insert_or_assign(&fn, kept);
    return kept ? stdx::option<const signature_regions&>{*kept} : stdx::none;
}

auto region_slots::known_signature(const instance& fn) -> stdx::option<const signature_regions&> {
    // One the linker provides was never written out as a function
    if (fn.linkage == gir::linkage::EXTERN) { return stdx::none; }
    if (const auto body{c_.borrows_of(fn)}; body && body->apart) { return apart_signature(fn); }
    if (const auto known{c_.signatures_.find(&fn)}; known != c_.signatures_.end()) {
        return *known->second;
    }
    const gsl::not_null<const signature_regions*> regions{
        c_.arena().make<signature_regions>(signature_of(fn))};
    // What a body gives isn't known while it is analyzed, as in a probe before its `return`
    const bool unknown{fn.infers_return && fn.return_type->get_kind() == types::type_kind::AUTO};
    if (!unknown) { c_.signatures_.insert_or_assign(&fn, regions); }
    return *regions;
}

auto region_slots::may_fail(const types::type& type) const -> bool {
    const auto of{c_.nominal_of(type)};
    if (!of || !of->creator || !c_.is_prelude_source(*of->owner)) { return false; }
    const auto& name{of->creator->source_name};
    return name == "Result" || name == "Option";
}

auto region_slots::describe_borrows(const instance& fn) -> stdx::option<std::string> {
    const auto known{known_signature(fn)};
    if (!known) { return stdx::none; }
    const auto&              regions{*known};
    const auto&              m{*fn.owner->uir};
    const auto               params{func_of(m, fn.func).params};
    std::vector<std::string> from;
    const auto               add{[&](std::string name) {
        if (!std::ranges::contains(from, name)) { from.emplace_back(std::move(name)); }
    }};
    for (const auto& slot : regions.result) {
        for (const auto wanted : slot) {
            // What a type parameter's value holds is no borrow of the function's own
            const auto what{regions.regions[wanted].what};
            if (what == term_kind::HELD) { continue; }
            if (what == term_kind::STATIC) { add("`'static`"); }
            for (usize i{0}; i < params.size() && i < regions.params.size(); ++i) {
                if (!std::ranges::any_of(regions.params[i].regions,
                                         [&](u32 held) { return regions.flows(held, wanted); })) {
                    continue;
                }
                record_reader rec{m, m.data_of(params[i]).pl.extra};
                add(fmt::format("`{}`", rec.str_field()));
            }
        }
    }
    if (from.empty()) { return stdx::none; }
    return fmt::format("{}", fmt::join(from, " or "));
}

} // namespace ghoti::sema::analysis::comp

namespace ghoti::sema::analysis {

auto analyzer::check_region_arity(inst_id inst, const operand& named) -> result<void> {
    const auto given{mod().regions_named_by(inst).size()};
    const auto known{comptime_value(named)};
    if (!known || !comp_.constants().is_type(*known)) { return {}; }
    const auto& type{comp_.constants().type_at(*known)};
    if (type.is_poison()) { return {}; }
    const auto declared{[&]() -> usize {
        if (const auto n{comp_.nominal_of(type)}) { return comp::region_slots::declared_count(*n); }
        // `Task<'ev>(auto)` is no type yet, so its constructor says
        const auto pattern{type.get_data().as_opt<types::ctor_pattern>()};
        if (!pattern) { return 0; }
        const auto& m{*comp_.unit_at(pattern->owner).uir};
        const auto  value{comp::yielded(m, m.body(m.decl_at(decl_id{pattern->decl}).value_body))};
        const auto  func{value ? as_inst(*value) : stdx::none};
        const auto  scope{func ? m.regions_declared_by(*func) : stdx::none};
        return scope ? m.region_scope_at(*scope).declared.size() : 0;
    }()};
    if (given == declared) { return {}; }
    const auto name{comp_.ctx().type_display_name(type)};
    return comp_.report(
        u_,
        src_of(inst),
        sema::error::REGION_ARITY,
        declared == 0 ? fmt::format("`{}` declares no region, so it takes none", name)
                      : fmt::format("`{}` declares {} region{}, and {} given; name them all, or "
                                    "leave them out",
                                    name,
                                    declared,
                                    declared == 1 ? "" : "s",
                                    given == 1 ? "1 is" : fmt::format("{} are", given)));
}

} // namespace ghoti::sema::analysis
