#include "region_slots.hh"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/id.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "syntax/builtins.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

namespace {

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

struct param_record {
    gsl::span<const inst_id>     type;
    bool                         is_self;
    ast::type_modifier::modifier modifier;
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

} // namespace

auto region_term::same_region(const region_term& other) const noexcept -> bool {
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
    case kind::HELD:   return index == other.index && same_type();
    case kind::HIDDEN: return same_type();
    default:           return false;
    }
}

auto signature_regions::flows(u32 longer, u32 shorter) const -> bool {
    return longer == shorter || regions[longer].what == term_kind::STATIC ||
           std::ranges::contains(outlives[longer], shorter);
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
    for (const auto& type : argument_types(n)) {
        if (type) { out.emplace_back(type.raw()); }
    }
    return out;
}

auto region_slots::borrows_unnamed(const nominal& n) -> hidden_borrow {
    const auto& known{c_.unnamed_borrows_};
    if (const auto found{known.find(n.type)}; found != known.end()) { return found->second; }
    // A type reached again through its own fields adds nothing to what it is known by
    c_.unnamed_borrows_.insert_or_assign(n.type, hidden_borrow::NONE);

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

auto region_slots::slots_of(const types::type& t) -> std::vector<region_slot> {
    std::vector<region_slot> out;
    add_slots(t, out);
    return out;
}

auto region_slots::add_slots(const types::type& t, std::vector<region_slot>& out) -> void {
    using types::type_kind;
    const auto& data{t.get_data()};
    switch (t.get_kind()) {
    case type_kind::REFERENCE:
        out.emplace_back<region_slot>({.what = slot_kind::BORROW, .is_mutable = writes_through(t)});
        return add_slots(data.as<types::reference>().underlying, out);
    case type_kind::SLICE:
        out.emplace_back<region_slot>({.what = slot_kind::BORROW, .is_mutable = writes_through(t)});
        return add_slots(data.as<types::slice>().underlying, out);
    case type_kind::ARRAY:  return add_slots(data.as<types::array>().underlying, out);
    case type_kind::STRUCT:
    case type_kind::UNION:  break;
    case type_kind::CLOSURE:
        for (const auto& capture : data.as<types::closure_t>().captures) {
            add_slots(*capture.storage_type, out);
        }
        return;
    case type_kind::FUNCTION:
        if (data.as<types::function>().erased) {
            out.emplace_back<region_slot>({.what = slot_kind::ERASED});
        }
        return;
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
    for (usize i{0}; i < declared_count(*n); ++i) {
        out.emplace_back<region_slot>({.what = slot_kind::DECLARED});
    }
    if (const auto hidden{borrows_unnamed(*n)}; hidden != hidden_borrow::NONE) {
        out.emplace_back<region_slot>(
            {.what = slot_kind::UNNAMED, .is_mutable = hidden == hidden_borrow::MUTABLE});
    }
    for (const auto arg : type_arguments(*n)) { add_slots(*arg, out); }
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
    out.resize(out.size() + slots_of(t).size(), region_term{.what = what});
}

auto region_slots::hold(const types::type& t, std::vector<region_term>& out) -> void {
    const auto count{slots_of(t).size()};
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
    for (const auto arg : type_arguments(n)) { hold(*arg, out); }
    return out;
}

auto region_slots::field_terms(const nominal& n, usize field) -> std::vector<region_term> {
    std::vector<region_term> out;
    const auto&              data{n.type->get_data()};
    const auto               st{data.as_opt<types::struct_t>()};
    const auto               un{data.as_opt<types::union_t>()};
    const auto               fields{st ? st->fields : un ? un->fields : decltype(st->fields){}};
    if (field >= fields.size() || !fields[field]) { return out; }
    const auto& type{*fields[field]};

    const auto& m{*n.owner->uir};
    const auto  t{n.synthesized ? tag::poison : m.tag_of(n.inst)};
    if (t != tag::struct_decl && t != tag::union_decl) {
        fill(term_kind::LOST, type, out);
        return out;
    }
    record_reader rec{m, m.data_of(n.inst).pl.extra};
    rec.skip_u32();
    if (t == tag::union_decl) { rec.skip_u32().skip_body(); }
    rec.skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    const auto count{rec.count()};
    if (field >= count) {
        fill(term_kind::LOST, type, out);
        return out;
    }
    for (usize i{0}; i < field; ++i) {
        rec.skip_str();
        if (t == tag::struct_decl) { rec.skip_u32().skip_body(); }
        rec.skip_body().skip_body();
    }
    rec.skip_str();
    if (t == tag::struct_decl) { rec.skip_u32(); }
    read_body({.u = n.owner, .self = n}, rec.body_field(), type, out);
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
            read_body({.u = in.impl->entry->owner}, rec.body_field(), self, out);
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
        const auto own{self_terms(in, *n.type)};
        out.insert(out.end(), own.begin(), own.end());
        return;
    }

    const auto declared{declared_count(n)};
    for (usize i{0}; i < declared; ++i) {
        out.emplace_back(regions.size() == declared ? term_of(*in.u, regions[i]) : region_term{});
    }
    if (borrows_unnamed(n) != hidden_borrow::NONE) { out.emplace_back(region_term{}); }

    // A type argument is written at its own place among those that are values
    if (const auto given{argument_types(n)}; !args.empty() && given.size() == args.size()) {
        for (usize i{0}; i < given.size(); ++i) {
            if (given[i]) { read(in, args[i], *given[i], out); }
        }
        return;
    }
    out.resize(start + slots_of(*n.type).size());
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
        out.emplace_back(regions.empty() ? region_term{} : term_of(*in.u, regions.front()));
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
        if (kind != type_kind::REFERENCE) { break; }
        borrow();
        return read(in, part(), data.as<types::reference>().underlying, out);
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
        rec.skip_ref().skip_ref();
        return read_nominal(in, *inst, *n, rec.refs_field(), out);
    }
    case tag::field_call: {
        const auto n{c_.nominal_of(t)};
        if (!n) { break; }
        record_reader rec{m, m.data_of(*inst).pl.extra};
        rec.skip_ref().skip_str().skip_u32().skip_ref();
        return read_nominal(in, *inst, *n, rec.refs_field(), out);
    }
    case tag::decl_val: {
        if (const auto n{c_.nominal_of(t)}) { return read_nominal(in, *inst, *n, {}, out); }
        // An alias such as `const Text = []'static u8` says what its own type does
        const auto& d{m.decl_at(decl_id{m.data_of(*inst).un.aux})};
        if (!d.has(decl_flags::CONSTANT) || !d.value_body) { break; }
        const auto value{yielded(m, m.body(d.value_body))};
        if (!value || !as_inst(*value) || *value == written) { break; }
        return read({.u = in.u}, *value, t, out);
    }
    case tag::field_val:
    case tag::own_type:
        if (const auto n{c_.nominal_of(t)}) { return read_nominal(in, *inst, *n, {}, out); }
        break;
    case tag::builtin: {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (static_cast<syntax::builtin_t>(rec.u32_field()) != syntax::builtin_t::THIS) { break; }
        const auto own{self_terms(in, t)};
        out.insert(out.end(), own.begin(), own.end());
        return;
    }
    case tag::type_of: {
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (rec.count() != 1) { break; }
        const auto operand{yielded(m, rec.body_field())};
        const auto named{operand ? as_inst(*operand) : stdx::none};
        const auto at{named ? std::ranges::find(in.params, *named) : in.params.end()};
        const auto index{static_cast<usize>(at - in.params.begin())};
        if (at == in.params.end() || index >= in.param_terms.size() ||
            in.param_terms[index].size() != slots_of(t).size()) {
            break;
        }
        out.insert(out.end(), in.param_terms[index].begin(), in.param_terms[index].end());
        return;
    }
    // A type parameter, which holds whatever the type it is given does
    case tag::capture:
    case tag::param:
        if (const auto n{c_.nominal_of(t)}; n && in.self && in.self->type == n->type) {
            return read_nominal(in, *inst, *n, {}, out);
        }
        return hold(t, out);
    default: break;
    }
    fill(term_kind::LOST, t, out);
}

namespace {

// Numbers the regions of one signature as it meets them
class region_numbering {
  public:
    explicit region_numbering(signature_regions& out) noexcept : out_{out} {}

    [[nodiscard]] auto number(const region_term& term) -> u32 {
        const auto found{std::ranges::find_if(
            out_.regions, [&](const region_term& known) { return known.same_region(term); })};
        if (found != out_.regions.end()) { return static_cast<u32>(found - out_.regions.begin()); }
        out_.regions.emplace_back(term);
        return static_cast<u32>(out_.regions.size() - 1);
    }

  private:
    signature_regions& out_;
};

} // namespace

auto region_slots::signature_of(const instance& fn) -> signature_regions {
    signature_regions out;
    region_numbering  numbering{out};
    const auto&       m{*fn.owner->uir};
    const auto        written{func_of(m, fn.func)};
    const auto&       ret{fn.generator ? *fn.generator->type : *fn.return_type};
    out.result_slots = slots_of(ret);

    const auto self{fn.self_type ? c_.nominal_of(*fn.self_type) : stdx::option<nominal&>{fn.scope}};
    std::vector<std::vector<region_term>> param_terms(written.params.size());
    reading                               in{
        .u = fn.owner, .impl = fn.impl, .params = written.params, .param_terms = param_terms};
    if (self) { in.self = *self; }

    // A closure takes its environment first, and a compile-time parameter takes no slot at all
    usize gir{fn.env ? 1UZ : 0UZ};
    for (usize i{0}; i < written.params.size(); ++i) {
        const bool runtime{i >= fn.bindings.size() || fn.bindings[i].has_slot};
        const auto param{param_of(m, written.params[i])};
        auto&      terms{param_terms[i]};
        auto&      added{out.params.emplace_back()};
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
            for (const auto& term : terms) { added.regions.emplace_back(numbering.number(term)); }
            continue;
        }
        const auto& type{*fn.params[gir++]};
        added.slots = slots_of(type);
        if (param.is_self && fn.self_type) {
            if (type.get_kind() == types::type_kind::REFERENCE) {
                const auto regions{m.regions_named_by(written.params[i])};
                terms.emplace_back(regions.empty() ? region_term{}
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
        for (const auto& term : terms) { added.regions.emplace_back(numbering.number(term)); }
    }

    std::vector<region_term> result;
    if (fn.infers_return || fn.generator) {
        fill(term_kind::LOST, ret, result);
    } else {
        read_body(in, written.ret, ret, result);
    }
    result.resize(out.result_slots.size(), region_term{.what = term_kind::LOST});

    // What an unwritten result borrows from: the receiver, else every argument that borrows
    const bool has_self{!written.params.empty() && param_of(m, written.params.front()).is_self};
    const auto borrowed_from{[&](bool is_mutable) {
        std::vector<u32> from;
        const auto       take{[&](const signature_regions::parameter& param) {
            for (usize i{0}; i < param.slots.size(); ++i) {
                const auto region{param.regions[i]};
                if (out.regions[region].what == term_kind::HELD) { continue; }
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
    for (usize i{0}; i < result.size(); ++i) {
        const auto& slot{out.result_slots[i]};
        out.result.emplace_back(result[i].what == term_kind::LOST ? everything()
                                : result[i].what == term_kind::UNWRITTEN
                                    ? borrowed_from(slot.is_mutable)
                                    : std::vector{numbering.number(result[i])});
    }

    // `'b: 'a`, and through it whatever `'a` outlives
    out.outlives.resize(out.regions.size());
    const auto bound{
        [&](const unit& u, const uir::region_ref& longer, const uir::region_ref& shorter) {
            const auto find{[&](const uir::region_ref& region) {
                const auto term{term_of(u, region)};
                return static_cast<usize>(
                    std::ranges::find_if(
                        out.regions, [&](const auto& known) { return known.same_region(term); }) -
                    out.regions.begin());
            }};
            const auto from{find(longer)};
            const auto to{find(shorter)};
            if (from < out.regions.size() && to < out.regions.size()) {
                out.outlives[from].emplace_back(static_cast<u32>(to));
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
        for (const auto& [subject, outlived] : list.bounds) { bound(u, subject, outlived); }
    }};
    add_scope(*fn.owner, m.regions_declared_by(fn.func));
    if (self) { add_scope(*self->owner, scope_of(*self)); }
    if (fn.impl) {
        const auto& entry{*fn.impl->entry};
        add_scope(*entry.owner, entry.owner->uir->regions_declared_by(entry.inst));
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

auto region_slots::known_signature(const instance& fn) -> stdx::option<const signature_regions&> {
    // One the linker provides was never written out as a function
    if (fn.linkage == gir::linkage::EXTERN) { return stdx::none; }
    if (const auto known{c_.signatures_.find(&fn)}; known != c_.signatures_.end()) {
        return *known->second;
    }
    const gsl::not_null<const signature_regions*> regions{
        c_.arena().make<signature_regions>(signature_of(fn))};
    c_.signatures_.insert_or_assign(&fn, regions);
    return *regions;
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
    const auto n{comp_.nominal_of(type)};
    const auto declared{n ? comp::region_slots::declared_count(*n) : 0UZ};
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
