#include "drops.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "generics.hh"
#include "gir/instruction.hh"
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
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

using namespace uir;

namespace {

constexpr std::string_view DROP{"Drop"};
constexpr std::string_view DROP_METHOD{"drop"};
constexpr std::string_view DROP_FUNCTION{"__ghoti_drop"};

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
    case tag::init_struct:
    case tag::init_array:
    case tag::with_init:
    case tag::array_lit:    return true;
    default:                return false;
    }
}

} // namespace

auto drops::needed(types::type& type) -> result<bool> { return comp::drops{a_.comp_}.needed(type); }

auto drops::analyze_drops(inst_id inst) -> result<operand> {
    auto       rec{a_.record(inst)};
    const auto carried{rec.ref_field()};
    const auto locals{rec.refs_field()};
    if (a_.comp_.checking_bounds() || a_.typing_) { return a_.void_value(); }

    std::vector<ref> dropped;
    for (const auto local : locals) {
        // One that failed to be made, or that only names a constant, has nothing to drop
        const auto held{a_.values_.find(*as_inst(local))};
        if (held == a_.values_.end()) { continue; }
        const auto& value{held->second};
        const bool  stored{value.is<gir::value>() || value.is<slot_value>() || value.is<place>() ||
                           value.is<comptime_place>() || value.is<ip::index>() ||
                           value.is<global_const>()};
        const auto  known{a_.comptime_value(value)};
        if (!stored || (known && a_.comp_.constants().is_type(*known))) { continue; }
        auto& type{a_.type_of(value)};
        if (type.is_poison() || !TRY(needed(type))) { continue; }
        dropped.emplace_back(local);
    }
    if (dropped.empty()) { return a_.void_value(); }

    if (a_.is_comptime()) {
        for (const auto local : dropped) { TRY(drop_at_comptime(*as_inst(local))); }
        return a_.void_value();
    }
    if (carried) { TRY(settle_carried(*carried)); }
    for (const auto local : dropped) { TRY(drop_local(inst, local)); }
    return a_.void_value();
}

auto drops::settle_carried(ref carried) -> result<void> {
    std::vector<ref> pending{carried};
    std::vector<ref> seen;
    while (!pending.empty()) {
        const auto next{pending.back()};
        pending.pop_back();
        const auto inst{as_inst(next)};
        if (!inst || std::ranges::contains(seen, next)) { continue; }
        seen.emplace_back(next);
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
    auto        slot{storage_of(binding)};
    if (!slot) {
        const auto held{a_.values_.at(binding)};
        auto&      type{a_.type_of(held)};
        const auto value{TRY(a_.as_runtime(held, src))};
        slot.emplace(a_.spill(value, type, false));
    }
    return drop_part(*slot, {.at = inst, .local = binding}, src);
}

auto drops::drop_part(const place& slot, drop_site site, const source& src) -> result<void> {
    // Something inside was moved out somewhere, so each part has a branch of its own
    const auto& parts{taken_parts()};
    const auto  taken{parts.find(site.local)};
    const bool  splits{
        taken != parts.end() && std::ranges::any_of(taken->second, [&](const auto& path) {
            return path.size() > site.path.size() &&
                   std::ranges::equal(gsl::span{path}.first(site.path.size()), site.path) &&
                   drops_field(*slot.pointee, path[site.path.size()]);
        })};
    const auto st{slot.pointee->get_data().as_opt<types::struct_t>()};
    if (splits && st) {
        const auto fields{std::vector(st->fields.begin(), st->fields.end())};
        const auto names{std::vector(st->field_names.begin(), st->field_names.end())};
        for (usize i{0}; i < fields.size(); ++i) {
            if (!fields[i] || !TRY(needed(*fields[i]))) { continue; }
            auto part{site};
            part.path.emplace_back(names[i]);
            TRY(drop_part(TRY(a_.field_place(slot, names[i], src)), std::move(part), src));
        }
        return {};
    }

    const auto dropping{a_.new_segment()};
    const auto after{a_.new_segment()};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto always{a_.constant(a_.comp_.constants().intern(true, bool_type), bool_type)};
    site.segment.emplace(*a_.builder_.get_segment());
    site.branch.emplace(a_.builder_.emit_cond_goto(always, dropping, after));
    a_.drop_sites_.emplace_back(std::move(site));
    a_.switch_to(dropping);
    {
        const auto branch{a_.runtime_branch()};
        TRY(call_drop(slot, src));
    }
    if (!a_.terminated()) { a_.emit_goto(after); }
    a_.switch_to(after);
    return {};
}

auto drops::call_drop(const place& slot, const source& src) -> result<void> {
    const auto decl{TRY(a_.comp_.prelude_decl(DROP_FUNCTION, a_.u_, src))};
    const auto generic{decl.as_opt<generic_ref>()};
    ASSERT(generic, "the function that drops a value is generic over its type");
    auto&            type{*a_.comp_.ctx().pool.value_type(*slot.pointee)};
    auto&            by_ref{a_.comp_.ctx().get_reference(types::mut::MUTABLE, type)};
    const gir::value self{a_.builder_.emit_address_of(slot.address, by_ref), by_ref};
    TRY(a_.call_generic(*generic->fn, {call_arg{.value = operand{self}}}, src, src));
    return {};
}

auto drops::drop_at_comptime(inst_id local) -> result<void> {
    // Dropped in reverse, on the one path taken, unless that path moved it
    if (a_.moved_.contains(local)) { return {}; }
    return {};
}

auto drops::drops_field(const types::type& type, std::string_view name) const -> bool {
    const auto& ctx{a_.comp_.ctx()};
    const auto  st{type.get_data().as_opt<types::struct_t>()};
    // A type's own drop needs it whole
    if (!st || ctx.move_only_types.contains(&type)) { return false; }
    const auto at{index_of(st->field_names, name)};
    return at && st->fields[*at] && types::needs_drop(ctx.drop_types, *st->fields[*at]);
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
        analyzer::part_path path;
        auto                at{as_inst(taken)};
        if (at && m.tag_of(*at) == tag::load) { at = as_inst(m.data_of(*at).un.operand); }
        while (at && (m.tag_of(*at) == tag::field_ptr || m.tag_of(*at) == tag::field_val)) {
            auto rec{a_.record(*at)};
            at = as_inst(*rec.ref_field());
            path.emplace_back(rec.str_field());
        }
        if (!at || path.empty()) { return; }
        std::ranges::reverse(path);
        auto& known{parts[*at]};
        if (!std::ranges::contains(known, path)) { known.emplace_back(std::move(path)); }
    }};
    // Any use of a field may be what takes it, which the move check then tells apart
    const auto scan{[&](this const auto& self, gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            const auto t{m.tag_of(inst)};
            const auto quiet{[](ref) {}};
            if (t == tag::field_call) {
                note(*a_.record(inst).ref_field());
                uir::each_operand(m, inst, quiet, self);
            } else if (may_take(t)) {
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

auto comp::drops::needed(types::type& type) -> result<bool> {
    // Resolving what a type holds is what marks each part that implements `Drop`
    std::vector<gsl::not_null<types::type*>> pending{&type};
    std::vector<gsl::not_null<types::type*>> seen;
    if (const auto known{c_.needs_drop_.find(&type)}; known != c_.needs_drop_.end()) {
        return known->second;
    }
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
    }
    const bool needs{types::needs_drop(c_.ctx_.drop_types, type)};
    c_.needs_drop_.insert_or_assign(&type, needs);
    return needs;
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
        c_.ctx_.drop_types.insert(n.type);
        c_.ctx_.move_only_types.insert(n.type);
        break;
    }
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

auto comp::drops::check_impl(const impl_entry& entry) -> void {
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
    if (!impl_where(*u.uir, entry.inst).empty()) {
        return reported("An impl of `Drop` covers every instance of its type, so it can't have a "
                        "`where` clause; decide inside `drop` what there is to release");
    }
    if (!names_drop(entry)) {
        return reported("An impl of `Drop` must name the interface `Drop`, as `std.Drop`, since "
                        "types are marked by it before anything is resolved");
    }
    if (!comp::impls{c_}.targets_nominal(entry)) {
        reported("Only a struct, a union or an enum can implement `Drop`");
    }
}

} // namespace ghoti::sema::analysis
