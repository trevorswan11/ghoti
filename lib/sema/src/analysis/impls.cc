#include "impls.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <functional>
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
#include <stdx/assert.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/ast.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "bounded_bodies.hh"
#include "conformance.hh"
#include "conversions.hh"
#include "decls.hh"
#include "drops.hh"
#include "dyn.hh"
#include "generics.hh"
#include "left_out.hh"
#include "markers.hh"
#include "module/sema/error.hh"
#include "modules.hh"
#include "operators.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/fixes.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "syntax/builtins.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

// An impl's parameter list, target body and interface body
struct impl_shape {
    gsl::span<const inst_id> params;
    gsl::span<const inst_id> interface;
    gsl::span<const inst_id> target;
};

[[nodiscard]] auto shape_of(const module_t& m, inst_id impl) -> impl_shape {
    record_reader rec{m, m.data_of(impl).pl.extra};
    const auto    params{rec.body_field()};
    const auto    interface{rec.body_field()};
    const auto    target{rec.body_field()};
    return impl_shape{.params = params, .interface = interface, .target = target};
}

// The instruction a body yields, if it ends in a `yield` of one
[[nodiscard]] auto yielded_inst(const module_t& m, gsl::span<const inst_id> body)
    -> stdx::option<inst_id> {
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    return as_inst(m.data_of(body.back()).un.operand);
}

// Whether `body` reads nothing but declarations and their members, so that it always gives the same
[[nodiscard]] auto names_only(const module_t& m, gsl::span<const inst_id> body) -> bool {
    return std::ranges::all_of(body, [&](inst_id inst) {
        const auto t{m.tag_of(inst)};
        bool       known{t == tag::decl_val || t == tag::decl_ref || t == tag::field_val ||
                         t == tag::field_ptr || t == tag::load || t == tag::yield};
        uir::each_operand(
            m,
            inst,
            [&](ref r) {
                const auto from{as_inst(r)};
                known = known && (!from || std::ranges::contains(body, *from));
            },
            [&](auto) { known = false; });
        return known;
    });
}

// How many impls may each depend on the next, through an interface they name or a `where` clause
constexpr usize MAX_APPLYING_DEPTH{128};

constexpr std::string_view REFERENCE_TARGET{
    "An impl can't target a reference: references are transparent, so the impl for `T` already "
    "covers `&T`"};

// The `builtin_t` a `builtin` instruction calls
[[nodiscard]] auto builtin_called(const module_t& m, inst_id inst) -> syntax::builtin_t {
    record_reader rec{m, m.data_of(inst).pl.extra};
    return static_cast<syntax::builtin_t>(rec.u32_field());
}

// Whether a parameterized impl's target has a shape its parameters can be matched through
[[nodiscard]] auto is_impl_shape(const module_t& m, inst_id inst) -> bool {
    switch (m.tag_of(inst)) {
    case tag::call:
    case tag::field_call:
    case tag::ptr_type:
    case tag::ptr_type_aligned:
    case tag::ref_type:
    // Among a constructor's arguments `&T` and `^T` are written as a borrow and an address are
    case tag::ref_of:
    case tag::address_of:
    case tag::slice_type:
    case tag::slice_type_aligned:
    case tag::array_type:
    case tag::tuple_type:         return true;
    case tag::builtin:            {
        using syntax::builtin_t;
        switch (builtin_called(m, inst)) {
        case builtin_t::INT:
        case builtin_t::FLOAT:
        case builtin_t::VECTOR:
        case builtin_t::ARRAY:
        case builtin_t::SLICE:
        case builtin_t::POINTER: return true;
        default:                 return false;
        }
    }
    default: return false;
    }
}

// The object `inst` takes a member of, through the load of one
[[nodiscard]] auto member_object(const module_t& m, inst_id inst) -> stdx::option<inst_id> {
    const auto read{m.tag_of(inst) == tag::load ? as_inst(m.data_of(inst).un.operand)
                                                : stdx::option<inst_id>{inst}};
    if (!read || (m.tag_of(*read) != tag::field_val && m.tag_of(*read) != tag::field_ptr)) {
        return stdx::none;
    }
    record_reader rec{m, m.data_of(*read).pl.extra};
    return as_inst(*rec.ref_field());
}

// Whether `inst` is a declaration's name or a path such as `std.sync.Mutex`
[[nodiscard]] auto names_through_modules(const module_t& m, inst_id inst) -> bool {
    if (m.tag_of(inst) == tag::decl_val) { return true; }
    // `builtin.Option`, whose module no declaration names
    const auto t{m.tag_of(inst)};
    if ((t == tag::field_val || t == tag::field_ptr) &&
        record_reader{m, m.data_of(inst).pl.extra}.ref_field() ==
            to_ref(well_known::builtin_module)) {
        return true;
    }
    const auto object{member_object(m, inst)};
    return object && names_through_modules(m, *object);
}

// The place among `params` of the parameter `arg` names, itself or as what a method captured
[[nodiscard]] auto param_named(const module_t&                        m,
                               gsl::span<const inst_id>               params,
                               gsl::span<const stdx::option<inst_id>> captured,
                               stdx::option<inst_id>                  arg) -> stdx::option<usize> {
    if (arg && m.tag_of(*arg) == tag::capture) {
        const auto slot{m.data_of(*arg).un.aux};
        arg = slot < captured.size() ? captured[slot] : stdx::none;
    }
    if (!arg) { return stdx::none; }
    const auto at{std::ranges::find(params, *arg)};
    if (at == params.end()) { return stdx::none; }
    return static_cast<usize>(at - params.begin());
}

// The instructions the closure a method's declaration yields captures, by slot
[[nodiscard]] auto method_captures_of(const module_t& m, const decl& d)
    -> std::vector<stdx::option<inst_id>> {
    const auto yielded{yielded_inst(m, m.body(d.value_body))};
    if (!yielded || m.tag_of(*yielded) != tag::closure) { return {}; }
    std::vector<stdx::option<inst_id>> out;
    record_reader                      rec{m, m.data_of(*yielded).pl.extra};
    rec.skip_ref();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        out.emplace_back(as_inst(*rec.ref_field()));
        rec.skip_u32().skip_str();
    }
    return out;
}

// The parameter a blanket impl, as `impl(T: type) I for T`, targets outright
[[nodiscard]] auto blanket_param(const module_t& m, inst_id impl) -> stdx::option<inst_id> {
    const auto shape{shape_of(m, impl)};
    const auto pattern{yielded_inst(m, shape.target)};
    if (!pattern || !std::ranges::contains(shape.params, *pattern)) { return stdx::none; }
    return pattern;
}

// Whether a blanket impl of `builtin` holds only where one of its questions about numbers does
[[nodiscard]] auto is_of_numbers(const module_t& m, inst_id impl) -> bool {
    const auto wheres{impl_where(m, impl)};
    if (!blanket_param(m, impl) || wheres.size() != 1 || !wheres.front().subject.empty()) {
        return false;
    }
    const auto call{yielded_inst(m, wheres.front().bound)};
    if (!call || m.tag_of(*call) != tag::call) { return false; }
    const auto callee{as_inst(*record_reader{m, m.data_of(*call).pl.extra}.ref_field())};
    if (!callee || m.tag_of(*callee) != tag::decl_val) { return false; }
    const auto name{m.string(m.decl_at(decl_id{m.data_of(*callee).un.aux}).name)};
    return name == "computes" || name == "has_bits" || name == "has_sign";
}

// Whether an impl written for `built` applies to `target`
[[nodiscard]] auto covers(const types::type& built, const types::type& target) -> bool {
    if (&built == &target || types::is_same_unqualified(built, target)) { return true; }
    if (built.get_kind() != target.get_kind()) { return false; }
    if (!built.is_constant() && target.is_constant()) { return false; }
    if (built.is_volatile() != target.is_volatile()) { return false; }
    const auto& b{built.get_data()};
    const auto& t{target.get_data()};
    if (const auto bs{b.as_opt<types::slice>()}) {
        const auto& ts{t.as<types::slice>()};
        return (!bs->null_terminated || ts.null_terminated) &&
               covers(bs->underlying, ts.underlying);
    }
    if (const auto ba{b.as_opt<types::array>()}) {
        const auto& ta{t.as<types::array>()};
        return ba->len == ta.len && (!ba->null_terminated || ta.null_terminated) &&
               covers(ba->underlying, ta.underlying);
    }
    if (const auto bp{b.as_opt<types::pointer>()}) {
        return covers(bp->underlying, t.as<types::pointer>().underlying);
    }
    if (const auto br{b.as_opt<types::reference>()}) {
        return covers(br->underlying, t.as<types::reference>().underlying);
    }
    return false;
}

} // namespace

auto impl_key_hash::operator()(const impl_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.entry.get()))};
    h.combine(static_cast<u64>(std::bit_cast<uptr>(key.target.get())));
    h.combine(static_cast<u64>(std::bit_cast<uptr>(key.interface)));
    return h.finalize();
}

auto impl_group_key_hash::operator()(const impl_group_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.target.get()))};
    h.combine(static_cast<u64>(std::bit_cast<uptr>(key.interface.raw())));
    return h.finalize();
}

auto compilation::more_specific(const impl_entry& more, const impl_entry& less) const -> bool {
    // A type's own derive names one type, where a parameterized impl covers many
    if (more.derived_for && !less.derived_for) {
        return !shape_of(*less.owner->uir, less.inst).params.empty();
    }
    return specific_over_.contains({&more, &less});
}

auto comp::impls::register_impl(const unit& u, decl_id decl) -> void {
    const auto& d{u.uir->decl_at(decl)};
    const auto  impl{yielded_inst(*u.uir, u.uir->body(d.value_body))};
    if (!impl || u.uir->tag_of(*impl) != tag::impl_decl) { return; }
    c_.impls_.emplace_back(c_.arena_.make<impl_entry>(impl_entry{
        .owner      = c_.units_[u.index],
        .decl       = decl,
        .inst       = *impl,
        .of_numbers = c_.is_prelude_source(u) && is_of_numbers(*u.uir, *impl),
        .negative   = (impl_flags(*u.uir, *impl) & flags::IMPL_NEGATIVE) != 0,
    }));
}

auto comp::impls::analyze_impl_roots(const unit& u, decl_id decl) -> void {
    const auto entry{std::ranges::find_if(c_.impls_, [&](const auto& e) {
        return e->owner.get() == c_.units_[u.index].get() && e->decl == decl;
    })};
    if (entry == c_.impls_.end()) { return; }

    // A parameterized impl's members are analyzed only for the targets that use them
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, (*entry)->inst)};
    if (!shape.params.empty()) {
        comp::bounded_bodies{c_}.note_bounded_impl(**entry);
        // An inherent impl of an imported module's ctor belongs to that module
        const auto call{yielded_inst(m, shape.target)};
        if (shape.interface.empty() && call && m.tag_of(*call) == tag::field_call) {
            record_reader rec{m, m.data_of(*call).pl.extra};
            const auto    callee{as_inst(*rec.ref_field())};
            analyzer      a{c_, u};
            const auto    object{
                callee && m.tag_of(*callee) == tag::decl_val
                    ? analysis::decls{a}.analyze_decl(decl_id{m.data_of(*callee).un.aux})
                    : result<operand>{stdx::err{stop::POISON}}};
            if (object && object->is<module_ref>()) {
                DISCARD(
                    c_.report(u,
                              m.src_of((*entry)->inst),
                              sema::error::ORPHAN_IMPL,
                              "an inherent `impl T` requires `T` to be declared in this module"));
            }
        }
        return;
    }

    const auto applied{plain_impl(**entry)};
    if (!applied || !*applied) { return; }
    auto&      impl{**applied};
    const auto ns{m.namespace_of(impl.entry->inst)};
    if (!ns) { return; }
    for (const auto member : ns->decls) {
        const auto& d{m.decl_at(member)};
        if (d.kind != decl_kind::VALUE || c_.is_deferred_error(u, d)) { continue; }
        const auto value{comp::decls{c_}.analyze_impl_decl(impl, member, *d.node)};
        if (value) { comp::bounded_bodies{c_}.note_if_generic(*value); }
    }
    analyze_defaults(impl);
}

auto comp::impls::analyze_defaults(impl_instance& impl) -> void {
    const auto iface{impl.interface ? c_.nominal_of(*impl.interface) : stdx::none};
    if (!iface) { return; }
    const auto& m{*impl.entry->owner->uir};
    const auto  ns{m.namespace_of(impl.entry->inst)};
    for (const auto& method : comp::dyn{c_}.interface_methods(*iface)) {
        const bool written{ns && std::ranges::any_of(ns->decls, [&](decl_id member) {
                               return m.string(m.decl_at(member).name) == method.name;
                           })};
        // The target's own method takes the default's place too
        if (written || comp::conformance{c_}.met_by_body(impl, method.name)) { continue; }
        const auto value{default_method(impl, method.name)};
        if (value && *value) { comp::bounded_bodies{c_}.note_if_generic(**value); }
    }
}

auto comp::impls::note_derived_defaults(types::type& target) -> void {
    const auto found{c_.impls_of(target)};
    if (!found) { return; }
    for (const auto impl : *found) {
        if (is_derived(*impl->entry)) { analyze_defaults(*impl); }
    }
}

auto comp::impls::check_own_derives(types::type& target) -> void {
    if (own_derives(target).empty()) { return; }
    DISCARD(scan_impls(target));
    note_derived_defaults(target);
}

auto comp::impls::check_bounded_impl(const impl_entry& entry) -> void {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (shape.params.empty()) { return; }
    comp::bounded_bodies{c_}.run_bounded_check([&] { DISCARD(bounded_impl_methods(entry)); });
}

auto comp::impls::bound_impl_stand_ins(analyzer&                                    a,
                                       const impl_entry&                            entry,
                                       gsl::span<const gsl::not_null<types::type*>> stand_ins,
                                       bool unbounded_dependent) -> result<bool> {
    const auto& m{*entry.owner->uir};

    // The bounds the impl's clause gives them, and facts about types built from them
    for (const auto& item : impl_where(m, entry.inst)) {
        if (item.subject.empty()) { continue; }
        const auto& at{m.src_of(item.bound.back())};
        auto&       iface{*TRY(a.eval_type(item.bound, at))};
        if (!types::is_bound_kind(iface.get_kind())) { return false; }
        for (const auto subject_type : TRY(where{a}.where_subjects(item.subject, at))) {
            auto& subject{*subject_type};
            if (const auto info{comp::bounded_bodies{c_}.stand_in_of(subject)}) {
                comp::bounded_bodies{c_}.add_bound(*info, iface, at);
                continue;
            }
            if (comp::bounded_bodies{c_}.stand_in_within(subject)) {
                comp::bounded_bodies{c_}.add_stand_in_fact(subject, iface);
            }
        }
    }

    // An unbounded parameter stays duck-typed where asked, its uses unjudged
    bool any_bounded{false};
    for (const auto stand_in : stand_ins) {
        auto& info{*comp::bounded_bodies{c_}.stand_in_of(*stand_in)};
        if (unbounded_dependent) {
            comp::bounded_bodies{c_}.set_dependent(info, info.bounds.empty());
        }
        any_bounded = any_bounded || !info.bounds.empty();
    }
    return any_bounded;
}

auto comp::impls::bounded_impl_methods(const impl_entry& entry) -> result<void> {
    const auto& u{*entry.owner};
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, entry.inst)};
    const auto& src{m.src_of(entry.inst)};

    // Each type parameter gets a stand-in, each value parameter an unknown value
    analyzer                                 a{c_, u};
    std::vector<gsl::not_null<types::type*>> stand_ins;
    std::vector<ip::index>                   values;
    for (const auto param : params_of(m, shape.params)) {
        record_reader p{m, m.data_of(param).pl.extra};
        const auto    name{p.str_field()};
        const auto    type_body{p.body_field()};
        p.skip_body();
        const bool pack{(p.u32_field() & flags::PARAM_PACK) != 0};
        const auto written{written_type(m, type_body)};

        // A pack of types is checked as one element named `Ts...` so the impl reads nicely
        if (pack && written == well_known::type_type) {
            auto&            stand_in{comp::bounded_bodies{c_}.make_stand_in(
                u, c_.lasting_name(fmt::format("{}...", name)), "impl")};
            const std::array elements{stand_in.get_ip_index()};
            stand_ins.emplace_back(&stand_in);
            a.bind_comptime_pack(param, elements);
            continue;
        }
        if (pack) { return {}; }
        if (written == well_known::type_type) {
            auto& stand_in{comp::bounded_bodies{c_}.make_stand_in(u, name, "impl")};
            a.bind(param, operand{stand_in.get_ip_index()});
            stand_ins.emplace_back(&stand_in);
            values.emplace_back(stand_in.get_ip_index());
            continue;
        }
        if (type_body.empty() || written == well_known::auto_type) { return {}; }
        auto& declared{*TRY(a.signature_type(type_body, m.src_of(param)))};
        values.emplace_back(comp::bounded_bodies{c_}.unknown_value(name, declared));
        a.bind(param, operand{values.back()});
    }

    // With no bounds to hold it to, a duck-typed impl's body waits for a real target
    const bool bounded{TRY(bound_impl_stand_ins(a, entry, stand_ins, true))};
    const bool judged{bounded || stand_ins.empty()};
    if (!judged) {
        for (const auto stand_in : stand_ins) {
            comp::bounded_bodies{c_}.set_dependent(*comp::bounded_bodies{c_}.stand_in_of(*stand_in),
                                                   true);
        }
    }

    // The impl applies to its target built over the stand-ins, as it would to any instance
    auto&      target{*TRY(a.eval_type(shape.target, src))};
    const auto iface{shape.interface.empty()
                         ? stdx::option<types::type&>{}
                         : stdx::option<types::type&>{*TRY(a.eval_type(shape.interface, src))}};
    const auto generic{
        c_.lasting_name(iface ? fmt::format("impl {} for {}",
                                            c_.ctx_.type_display_name(*iface),
                                            c_.ctx_.type_display_name(target))
                              : fmt::format("impl {}", c_.ctx_.type_display_name(target)))};
    for (const auto stand_in : stand_ins) {
        comp::bounded_bodies{c_}.stand_in_of(*stand_in)->generic = generic;
    }

    // A builtin given unknown values makes a type no pattern matches, so its impl is made directly
    const bool open{comp::bounded_bodies{c_}.stand_in_of(target) &&
                    !std::ranges::contains(stand_ins, gsl::not_null{&target})};
    const auto applied{open ? stdx::option<impl_instance&>{*TRY(
                                  impl_over_unknown(entry, target, std::move(values)))}
                            : TRY(applied_impl(entry, target))};
    if (!applied) { return {}; }

    // Each method the impl writes is analyzed into a function nothing keeps
    const auto ns{m.namespace_of(entry.inst)};
    if (!ns) { return {}; }
    for (const auto member : ns->decls) {
        const auto& d{m.decl_at(member)};
        if (d.kind != decl_kind::VALUE || !d.node) { continue; }
        const auto value{comp::decls{c_}.analyze_impl_decl(*applied, member, *d.node)};
        if (value) { comp::bounded_bodies{c_}.check_method(*value, judged); }
    }
    return {};
}

auto comp::impls::impl_over_unknown(const impl_entry&      entry,
                                    types::type&           target,
                                    std::vector<ip::index> params)
    -> result<gsl::not_null<impl_instance*>> {
    const auto interface{TRY(impl_interface(entry, params))};
    return c_.arena_.make<impl_instance>(impl_instance{
        .entry     = &entry,
        .target    = &target,
        .params    = std::move(params),
        .interface = interface,
        .prefix    = impl_symbol_prefix(entry, target),
    });
}

auto comp::impls::plain_impl(const impl_entry& entry) -> result<stdx::option<impl_instance&>> {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (!shape.params.empty()) { return stdx::option<impl_instance&>{}; }
    analyzer   a{c_, *entry.owner};
    const auto target{TRY(a.eval_type(shape.target, m.src_of(entry.inst)))};
    return applied_impl(entry, *target);
}

auto comp::impls::resolving_target(const impl_entry& entry) const -> bool {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (!shape.params.empty()) { return false; }
    const auto named{yielded_inst(m, shape.target)};
    if (!named || m.tag_of(*named) != tag::decl_val) { return false; }
    return c_.is_resolving(*entry.owner, decl_id{m.data_of(*named).un.aux});
}

auto comp::impls::targets(const impl_entry& entry, nominal& n) -> result<bool> {
    if (!resolving_target(entry)) { return TRY(match_impl(entry, *n.type)).has_value(); }
    // A declaration still resolving makes the type it declares
    const auto& m{*entry.owner->uir};
    const auto  named{*yielded_inst(m, shape_of(m, entry.inst).target)};
    return entry.owner == n.owner && n.declaring_decl == decl_id{m.data_of(named).un.aux};
}

auto comp::impls::targets_nominal(const impl_entry& entry) -> bool {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (!shape.params.empty()) {
        const auto pattern{yielded_inst(m, shape.target)};
        return pattern &&
               (m.tag_of(*pattern) == tag::call || m.tag_of(*pattern) == tag::field_call);
    }
    analyzer   a{c_, *entry.owner};
    const auto target{a.eval_type(shape.target, m.src_of(entry.inst))};
    if (!target) { return true; }
    const auto kind{(*target)->get_kind()};
    const auto n{c_.nominal_of(**target)};
    return n && !n->synthesized &&
           (kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
            kind == types::type_kind::ENUM);
}

auto comp::impls::pattern_mentions(const impl_entry& entry, inst_id call, inst_id param)
    -> result<bool> {
    const auto& m{*entry.owner->uir};
    if (!is_impl_shape(m, call)) { return false; }
    std::vector<ref> parts;
    record_reader    rec{m, m.data_of(call).pl.extra};
    switch (m.tag_of(call)) {
    case tag::call:
    case tag::field_call: {
        const auto ctor{TRY(called_ctor(entry, call))};
        if (ctor) { parts.assign(ctor->args.begin(), ctor->args.end()); }
        break;
    }
    case tag::tuple_type: {
        const auto elems{rec.refs_field()};
        parts.assign(elems.begin(), elems.end());
        break;
    }
    case tag::builtin: {
        const auto args{rec.skip_u32().refs_field()};
        parts.assign(args.begin(), args.end());
        break;
    }
    case tag::array_type:
        if (const auto len{rec.ref_field()}) { parts.emplace_back(*len); }
        parts.emplace_back(*rec.ref_field());
        break;
    default: parts.emplace_back(*rec.ref_field()); break;
    }
    for (const auto arg : parts) {
        const auto inst{as_inst(arg)};
        if (!inst) { continue; }
        if (*inst == param || TRY(pattern_mentions(entry, *inst, param))) { return true; }
    }
    return false;
}

auto comp::impls::impl_params_for(const impl_entry&                     entry,
                                  types::type&                          target,
                                  stdx::option<types::type&>            wanted,
                                  std::vector<stdx::option<ip::index>>* partial)
    -> result<stdx::option<std::vector<ip::index>>> {
    // A nested or local type's derive applies to that type alone
    if (entry.derived_for) {
        if (entry.derived_for.raw() != &target) { return stdx::option<std::vector<ip::index>>{}; }
        return stdx::option<std::vector<ip::index>>{std::vector<ip::index>{}};
    }

    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    const auto& src{m.src_of(entry.inst)};

    // A plain impl names its target outright
    if (shape.params.empty()) {
        // A target that failed to evaluate reported its error where the impl is written
        if (c_.broken_impls_.contains(&entry)) { return stdx::option<std::vector<ip::index>>{}; }
        analyzer   a{c_, *entry.owner};
        const auto named{a.eval_type(shape.target, src)};
        if (!named && named.error() == stop::POISON) {
            c_.mark_broken(entry);
            return stdx::option<std::vector<ip::index>>{};
        }
        if (TRY(named)->get_kind() == types::type_kind::REFERENCE) {
            c_.mark_broken(entry);
            return c_.report(
                *entry.owner, src, sema::error::TYPE_MISMATCH, std::string{REFERENCE_TARGET});
        }
        c_.impl_names_[&entry].target.emplace(**named);
        if (named->get() != &target) { return stdx::option<std::vector<ip::index>>{}; }
        return stdx::option<std::vector<ip::index>>{std::vector<ip::index>{}};
    }

    // A parameterized impl matches the instances of the ctor it calls with its parameters
    if (c_.broken_impls_.contains(&entry)) { return stdx::option<std::vector<ip::index>>{}; }
    const auto pattern{yielded_inst(m, shape.target)};
    // Error attaches to the impl site; the impl matches nothing, so lookup continues to others
    const auto broken{
        [&](std::string_view message) -> result<stdx::option<std::vector<ip::index>>> {
            c_.mark_broken(entry);
            DISCARD(c_.report(*entry.owner, src, sema::error::TYPE_MISMATCH, std::string{message}));
            return stdx::option<std::vector<ip::index>>{};
        }};
    if (pattern && m.tag_of(*pattern) == tag::ref_type) { return broken(REFERENCE_TARGET); }

    impl_unification unified{.bound = std::vector<stdx::option<ip::index>>(shape.params.size())};

    // A blanket impl applies to every type, as far as its `where` clause lets it
    const auto blanket{blanket_param(m, entry.inst)};
    if (blanket) {
        record_reader p{m, m.data_of(*blanket).pl.extra};
        p.skip_str();
        if (written_type(m, p.body_field()) != well_known::type_type) {
            return broken("A blanket impl targets a `type` parameter");
        }
        if (shape.interface.empty()) {
            return broken("A blanket impl implements an interface; `impl(T: type) T` would give "
                          "every type its members");
        }
        const auto at{std::ranges::find(shape.params, *blanket) - shape.params.begin()};
        unified.bound[static_cast<usize>(at)].emplace(target.get_ip_index());
    }
    // A target naming none of the parameters is one type, and the interface fixes them all
    const bool shaped{pattern && is_impl_shape(m, *pattern)};
    if (!blanket && !shaped) {
        const bool names_type{!pattern || names_through_modules(m, *pattern) ||
                              m.tag_of(*pattern) == tag::int_type};
        if (shape.target.empty() || !names_type) {
            return broken(
                "A parameterized impl's target calls a type constructor with its parameters");
        }
        analyzer   a{c_, *entry.owner};
        const auto named{a.eval_type(shape.target, src)};
        if (!named) {
            if (named.error() == stop::POISON) { c_.mark_broken(entry); }
            return stdx::option<std::vector<ip::index>>{};
        }
        if (named->get() != &target) { return stdx::option<std::vector<ip::index>>{}; }
    }
    if (shaped) {
        const bool calls{m.tag_of(*pattern) == tag::call || m.tag_of(*pattern) == tag::field_call};
        if (calls && !TRY(called_ctor(entry, *pattern))) {
            return broken(
                "A parameterized impl's target calls a type constructor declared by name");
        }
        if (!TRY(unify_impl_shape(entry, shape.params, *pattern, target, unified))) {
            return stdx::option<std::vector<ip::index>>{};
        }
    }

    // A parameter the target leaves open comes from the interface asked for
    if (std::ranges::any_of(unified.bound, [](const auto& v) { return !v.has_value(); })) {
        const auto iface_pattern{yielded_inst(m, shape.interface)};
        for (usize k{0}; k < shape.params.size(); ++k) {
            if (unified.bound[k]) { continue; }
            if (!iface_pattern || !TRY(pattern_mentions(entry, *iface_pattern, shape.params[k]))) {
                return broken("Each impl parameter must be an argument of a type constructor the "
                              "target or the interface calls");
            }
        }
        if (!wanted) {
            c_.interface_bound_.insert(impl_key{.entry = &entry, .target = &target});
            if (!std::ranges::contains(c_.bound_entries_, gsl::not_null{&entry})) {
                c_.bound_entries_.emplace_back(&entry);
            }
            if (partial) { *partial = unified.bound; }
            return stdx::option<std::vector<ip::index>>{};
        }
        const bool fixed_before{unified.fixed};
        if (!TRY(unify_impl_target(entry, shape.params, *iface_pattern, *wanted, unified)) ||
            std::ranges::any_of(unified.bound, [](const auto& v) { return !v.has_value(); })) {
            return stdx::option<std::vector<ip::index>>{};
        }
        // Fixed interface arguments are checked against the interface the impl builds
        unified.fixed = fixed_before;
    }

    std::vector<ip::index> values;
    values.reserve(unified.bound.size());
    for (const auto value : unified.bound) { values.emplace_back(*value); }

    // Fixed arguments match when the target, built from the bound parameters, covers this type
    if (unified.fixed && shaped) {
        analyzer a{c_, *entry.owner};
        for (usize k{0}; k < shape.params.size(); ++k) {
            bind_impl_param(a, m, shape.params[k], values[k]);
        }
        const auto built{TRY(a.eval_type(shape.target, src))};
        if (!covers(*built, target)) { return stdx::option<std::vector<ip::index>>{}; }
    }

    return stdx::option<std::vector<ip::index>>{std::move(values)};
}

auto comp::impls::module_named(const impl_entry& entry, inst_id inst)
    -> result<stdx::option<module_ref>> {
    const auto& m{*entry.owner->uir};
    if (m.tag_of(inst) == tag::decl_val) {
        analyzer   a{c_, *entry.owner};
        const auto named{TRY(analysis::decls{a}.analyze_decl(decl_id{m.data_of(inst).un.aux}))};
        const auto module{named.as_opt<module_ref>()};
        return module ? stdx::option<module_ref>{*module} : stdx::none;
    }
    const auto object{member_object(m, inst)};
    const auto holder{object ? TRY(module_named(entry, *object)) : stdx::none};
    if (!holder) { return stdx::option<module_ref>{}; }
    const auto    read{m.tag_of(inst) == tag::load ? *as_inst(m.data_of(inst).un.operand) : inst};
    record_reader rec{m, m.data_of(read).pl.extra};
    rec.skip_ref();
    const auto member{TRY(
        comp::modules{c_}.module_member(*holder, rec.str_field(), *entry.owner, m.src_of(inst)))};
    const auto module{member.as_opt<module_ref>()};
    return module ? stdx::option<module_ref>{*module} : stdx::none;
}

auto comp::impls::called_ctor(const impl_entry& entry, inst_id call)
    -> result<stdx::option<ctor_call>> {
    // The ctor is a declaration of this module, or a member of an imported one as `std.Option`
    const auto&           m{*entry.owner->uir};
    const auto&           src{m.src_of(call)};
    record_reader         rec{m, m.data_of(call).pl.extra};
    const auto            object{*rec.ref_field()};
    const auto            callee{as_inst(object)};
    stdx::option<decl_id> ctor_decl;
    const unit*           ctor_unit{entry.owner.get()};
    if (m.tag_of(call) == tag::call) {
        rec.skip_ref();
        if (callee && m.tag_of(*callee) == tag::decl_val) {
            const decl_id decl{m.data_of(*callee).un.aux};
            ctor_decl.emplace(decl);

            // A declaration may alias a ctor declared elsewhere, as `const Result = std.Result`
            const auto& d{m.decl_at(decl)};
            const auto  init{d.value_body ? yielded_inst(m, m.body(d.value_body)) : stdx::none};
            if (init && names_through_modules(m, *init)) {
                analyzer   a{c_, *entry.owner};
                const auto named{TRY(analysis::decls{a}.analyze_decl(decl))};
                if (const auto g{named.as_opt<generic_ref>()}) {
                    ctor_decl.emplace(g->fn->decl);
                    ctor_unit = g->fn->owner.get();
                }
            }
        }
    } else {
        const auto name{rec.str_field()};
        rec.skip_u32().skip_ref();
        if (object == to_ref(well_known::builtin_module)) {
            const auto member{TRY(c_.prelude_decl(name, *entry.owner, src))};
            if (const auto g{member.as_opt<generic_ref>()}) {
                ctor_decl.emplace(g->fn->decl);
                ctor_unit = g->fn->owner.get();
            }
        }
        // The member may alias the ctor, so the generic it names is the one matched
        if (const auto module{callee ? TRY(module_named(entry, *callee)) : stdx::none}) {
            const auto member{
                TRY(comp::modules{c_}.module_member(*module, name, *entry.owner, src))};
            if (const auto g{member.as_opt<generic_ref>()}) {
                ctor_decl.emplace(g->fn->decl);
                ctor_unit = g->fn->owner.get();
            }
        }
    }

    if (!ctor_decl) { return stdx::option<ctor_call>{}; }
    const auto args{rec.refs_field()};
    return stdx::option<ctor_call>{ctor_call{
        .decl = *ctor_decl, .owner = ctor_unit, .args = args, .pack_mask = rec.words_field()}};
}

auto comp::impls::unify_impl_target(const impl_entry&        entry,
                                    gsl::span<const inst_id> params,
                                    inst_id                  call,
                                    types::type&             target,
                                    impl_unification&        unified) -> result<bool> {
    const auto& m{*entry.owner->uir};
    const auto  n{c_.nominal_of(target)};
    const auto  ctor{TRY(called_ctor(entry, call))};
    if (!n || !n->creator || !ctor) { return false; }
    const auto& creator{*n->creator};
    if (creator.owner.get() != ctor->owner.get() || creator.decl != ctor->decl) { return false; }

    // The instance's arguments in order, a pack's values each in its own place
    std::vector<ip::index> values;
    for (const auto& binding : creator.bindings) {
        if (binding.value) {
            values.emplace_back(*binding.value);
        } else {
            values.insert(values.end(), binding.pack_values.begin(), binding.pack_values.end());
        }
    }
    const auto spread{[&](usize j) {
        return j / 32 < ctor->pack_mask.size() && ((ctor->pack_mask[j / 32] >> (j % 32)) & 1U) != 0;
    }};

    // An argument naming a parameter binds it, a ctor call unifies with the instance passed
    if (ctor->args.size() >
        values.size() + (!ctor->args.empty() && spread(ctor->args.size() - 1))) {
        return false;
    }
    for (usize j{0}; j < ctor->args.size(); ++j) {
        if (spread(j)) {
            const auto param{param_named(m, params, unified.captured, as_inst(ctor->args[j]))};
            if (j + 1 != ctor->args.size() || !param) {
                unified.fixed = true;
                return true;
            }
            const gsl::span rest{values.data() + j, values.size() - j};
            auto&           slot{unified.bound[*param]};
            const auto      packed{pack_array(rest)};
            if (slot && *slot != packed) { return false; }
            slot.emplace(packed);
            return true;
        }
        if (j >= values.size()) { return false; }
        const auto value{values[j]};
        const auto arg{as_inst(ctor->args[j])};
        if (const auto param{param_named(m, params, unified.captured, arg)}) {
            // A parameter named twice takes one value
            auto& slot{unified.bound[*param]};
            if (slot && *slot != value) { return false; }
            slot.emplace(value);
            continue;
        }

        const bool nested{arg &&
                          (m.tag_of(*arg) == tag::call || m.tag_of(*arg) == tag::field_call)};
        if (nested && c_.constants().is_type(value) && TRY(called_ctor(entry, *arg))) {
            if (!TRY(unify_impl_target(
                    entry, params, *arg, c_.constants().type_at(value), unified))) {
                return false;
            }
            continue;
        }
        if (arg && !nested && is_impl_shape(m, *arg) && c_.constants().is_type(value)) {
            if (!TRY(unify_impl_shape(
                    entry, params, *arg, c_.constants().type_at(value), unified))) {
                return false;
            }
            unified.fixed = true;
            continue;
        }
        unified.fixed = true;
    }
    return true;
}

auto comp::impls::pack_array(gsl::span<const ip::index> values) -> ip::index {
    std::vector<stdx::option<ip::index>> elements(values.begin(), values.end());
    const bool                           types{
        std::ranges::all_of(values, [&](ip::index v) { return c_.constants().is_type(v); })};
    auto& element{types || values.empty()
                      ? c_.ctx_.get_builtin_resolved_type(types::type_kind::TYPE)
                      : *c_.constants().value_at(values.front()).type};
    auto& array{c_.ctx_.get_array(types::mut::CONSTANT, false, values.size(), element)};
    return c_.constants().intern(ip::aggregate_value{std::move(elements)}, array);
}

auto comp::impls::bind_impl_param(analyzer& a, const module_t& m, inst_id param, ip::index value)
    -> void {
    record_reader p{m, m.data_of(param).pl.extra};
    p.skip_str();
    p.skip_body();
    p.skip_body();
    if ((p.u32_field() & flags::PARAM_PACK) == 0) {
        a.bind(param, operand{value});
        return;
    }
    std::vector<ip::index> values;
    for (const auto element :
         c_.constants().value_at(value).data.as<ip::aggregate_value>().elements) {
        values.emplace_back(*element);
    }
    a.bind_comptime_pack(param, values);
}

auto comp::impls::impl_param_type(const impl_entry& entry, inst_id param)
    -> result<gsl::not_null<types::type*>> {
    const auto&   m{*entry.owner->uir};
    record_reader p{m, m.data_of(param).pl.extra};
    p.skip_str();
    analyzer a{c_, *entry.owner};
    return a.signature_type(p.body_field(), m.src_of(param));
}

auto comp::impls::unify_impl_shape(const impl_entry&        entry,
                                   gsl::span<const inst_id> params,
                                   inst_id                  shape,
                                   types::type&             target,
                                   impl_unification&        unified) -> result<bool> {
    const auto&   m{*entry.owner->uir};
    record_reader rec{m, m.data_of(shape).pl.extra};

    // A parameter written alone takes the value in its place, and one named twice takes one value
    const auto param_at{[&](ref arg) -> stdx::option<usize> {
        return param_named(m, params, unified.captured, as_inst(arg));
    }};
    const auto bind{[&](usize k, ip::index value) -> bool {
        auto& slot{unified.bound[k]};
        if (slot && *slot != value) { return false; }
        slot.emplace(value);
        return true;
    }};

    // An element is matched without the qualifiers its container gives it
    const auto element{[&](ref elem_ref, types::type& elem) -> result<bool> {
        auto& value{*c_.ctx_.pool.value_type(elem)};
        if (const auto k{param_at(elem_ref)}) { return bind(*k, value.get_ip_index()); }
        const auto inst{as_inst(elem_ref)};
        if (!inst || !is_impl_shape(m, *inst)) {
            unified.fixed = true;
            return true;
        }
        return unify_impl_shape(entry, params, *inst, value, unified);
    }};

    // `mut` asks for a mutable container, `volatile`, `mut?` and `align` are checked when built
    const auto container{[&](u32 bits, types::type_kind kind) -> bool {
        if (target.get_kind() != kind) { return false; }
        if ((bits & flags::MUT) != 0 && target.is_constant()) { return false; }
        if ((bits & (flags::VOLATILE | flags::POLY)) != 0) { unified.fixed = true; }
        return true;
    }};

    switch (m.tag_of(shape)) {
    case tag::call:
    case tag::field_call: {
        const auto n{c_.nominal_of(target)};
        if (!n || !n->creator) { return false; }
        return unify_impl_target(entry, params, shape, *n->type, unified);
    }
    case tag::ptr_type:
    case tag::ptr_type_aligned:
    case tag::ref_type:
    case tag::ref_of:
    case tag::address_of:
    case tag::slice_type:
    case tag::slice_type_aligned: {
        const auto elem_ref{*rec.ref_field()};
        const auto bits{rec.u32_field()};
        const auto t{m.tag_of(shape)};
        if (t == tag::ptr_type_aligned || t == tag::slice_type_aligned) { unified.fixed = true; }
        const auto& data{target.get_data()};
        if (t == tag::ref_type || t == tag::ref_of) {
            if (!container(bits, types::type_kind::REFERENCE)) { return false; }
            return element(elem_ref, data.as<types::reference>().underlying);
        }
        if (t == tag::ptr_type || t == tag::ptr_type_aligned || t == tag::address_of) {
            if (!container(bits, types::type_kind::POINTER)) { return false; }
            return element(elem_ref, data.as<types::pointer>().underlying);
        }
        if (!container(bits, types::type_kind::SLICE)) { return false; }
        const auto& s{data.as<types::slice>()};
        if ((bits & flags::SENTINEL) != 0 && !s.null_terminated) { return false; }
        return element(elem_ref, s.underlying);
    }
    case tag::array_type: {
        const auto len_ref{rec.ref_field()};
        const auto elem_ref{*rec.ref_field()};
        const auto bits{rec.u32_field()};
        if (!len_ref || !container(bits, types::type_kind::ARRAY)) { return false; }
        const auto& arr{target.get_data().as<types::array>()};
        if ((bits & flags::SENTINEL) != 0 && !arr.null_terminated) { return false; }
        if (const auto k{param_at(*len_ref)}) {
            auto& declared{*TRY(impl_param_type(entry, params[*k]))};
            if (!bind(*k, intern_length(c_.constants(), arr.len, declared))) { return false; }
        } else {
            unified.fixed = true;
        }
        return element(elem_ref, arr.underlying);
    }
    case tag::tuple_type: {
        const auto elems{rec.refs_field()};
        const auto bits{rec.u32_field()};
        const auto tuple{types::tuple_of(target)};
        if (!tuple || tuple->is_c_abi != ((bits & flags::AGG_EXTERN) != 0)) { return false; }

        // A trailing `Ts...` takes every element past the ones written before it
        const bool spreads{(bits & flags::TUPLE_SPREAD) != 0};
        const auto fixed{spreads ? elems.size() - 1 : elems.size()};
        const auto count{tuple->fields.size()};
        if (spreads ? count < fixed : count != fixed) { return false; }
        for (usize i{0}; i < fixed; ++i) {
            if (!TRY(element(elems[i], tuple->type_at(i)))) { return false; }
        }
        if (!spreads) { return true; }

        const auto pack{param_at(elems.back())};
        if (!pack) {
            unified.fixed = true;
            return true;
        }
        std::vector<ip::index> rest;
        for (usize i{fixed}; i < count; ++i) {
            rest.emplace_back(c_.ctx_.pool.value_type(tuple->type_at(i))->get_ip_index());
        }
        return bind(*pack, pack_array(rest));
    }
    case tag::builtin: {
        // A type builtin matches every type it can build, binding the params written in its args
        using syntax::builtin_t;
        const auto which{static_cast<builtin_t>(rec.u32_field())};
        const auto args{rec.refs_field()};
        const auto names{[&] -> gsl::span<const std::string_view> {
            static constexpr std::array INT{std::string_view{"signedness"},
                                            std::string_view{"bits"}};
            static constexpr std::array FLOAT{std::string_view{"bits"}};
            static constexpr std::array VECTOR{std::string_view{"len"}, std::string_view{"child"}};
            static constexpr std::array ARRAY{std::string_view{"len"},
                                              std::string_view{"child"},
                                              std::string_view{"sentinel"},
                                              std::string_view{"is_volatile"}};
            static constexpr std::array SLICE{std::string_view{"child"},
                                              std::string_view{"sentinel"},
                                              std::string_view{"is_mut"},
                                              std::string_view{"is_volatile"},
                                              std::string_view{"alignment"}};
            static constexpr std::array POINTER{std::string_view{"child"},
                                                std::string_view{"is_mut"},
                                                std::string_view{"is_volatile"},
                                                std::string_view{"alignment"}};
            switch (which) {
            case builtin_t::INT:     return INT;
            case builtin_t::FLOAT:   return FLOAT;
            case builtin_t::VECTOR:  return VECTOR;
            case builtin_t::ARRAY:   return ARRAY;
            case builtin_t::SLICE:   return SLICE;
            case builtin_t::POINTER: return POINTER;
            default:                 return {};
            }
        }()};

        // The kind each one builds
        const auto  kind{target.get_kind()};
        const auto& data{target.get_data()};
        switch (which) {
        case builtin_t::INT:
            if (kind != types::type_kind::INT) { return false; }
            break;
        case builtin_t::FLOAT:
            if (!types::is_float(kind)) { return false; }
            break;
        case builtin_t::VECTOR:
            if (!types::vector_of(target)) { return false; }
            break;
        case builtin_t::ARRAY:
            if (kind != types::type_kind::ARRAY) { return false; }
            break;
        case builtin_t::SLICE:
            if (kind != types::type_kind::SLICE) { return false; }
            break;
        case builtin_t::POINTER:
            if (kind != types::type_kind::POINTER) { return false; }
            break;
        default: unified.fixed = true; return true;
        }

        // Written by position, or as one descriptor naming its fields
        const auto desc{args.size() == 1 ? as_inst(args[0]) : stdx::none};
        std::vector<std::pair<std::string_view, ref>> given;
        if (desc && m.tag_of(*desc) == tag::init_struct) {
            record_reader fields{m, m.data_of(*desc).pl.extra};
            fields.skip_ref();
            const auto count{fields.count()};
            for (u32 i{0}; i < count; ++i) {
                const auto name{fields.str_field()};
                given.emplace_back(name, *fields.ref_field());
            }
        } else if (args.size() <= names.size()) {
            for (usize i{0}; i < args.size(); ++i) { given.emplace_back(names[i], args[i]); }
        } else {
            unified.fixed = true;
            return true;
        }

        // What the target has for each field a builtin's descriptor names
        const auto at{m.src_of(shape)};
        const auto child_of{[&] -> types::type& {
            if (const auto vec{types::vector_of(target)}) { return vec->underlying; }
            if (const auto arr{data.as_opt<types::array>()}) { return arr->underlying; }
            if (const auto sl{data.as_opt<types::slice>()}) { return sl->underlying; }
            return data.as<types::pointer>().underlying;
        }};
        const auto count_of{[&](std::string_view name) -> types::element_count {
            if (name == "bits") {
                if (const auto info{data.as_opt<types::integer>()}) { return info->bits; }
                return types::float_bits(kind);
            }
            if (const auto vec{types::vector_of(target)}) { return vec->len; }
            return data.as<types::array>().len;
        }};
        const auto flag_of{[&](std::string_view name) -> stdx::option<bool> {
            if (name == "is_mut") { return !target.is_constant(); }
            if (name == "is_volatile") { return target.is_volatile(); }
            if (name == "sentinel") {
                if (const auto arr{data.as_opt<types::array>()}) { return arr->null_terminated; }
                if (const auto sl{data.as_opt<types::slice>()}) { return sl->null_terminated; }
            }
            return stdx::none;
        }};
        for (const auto& [name, value] : given) {
            if (!std::ranges::contains(names, name)) {
                unified.fixed = true;
                continue;
            }
            if (name == "child") {
                if (!TRY(element(value, child_of()))) { return false; }
                continue;
            }
            const auto k{param_at(value)};
            if (!k) {
                unified.fixed = true;
                continue;
            }

            auto& declared{*TRY(impl_param_type(entry, params[*k]))};
            if (name == "bits" || name == "len") {
                if (!bind(*k, intern_length(c_.constants(), count_of(name), declared))) {
                    return false;
                }
                continue;
            }
            if (const auto flag{flag_of(name)}) {
                if (!bind(*k, c_.constants().intern(*flag, declared))) { return false; }
                continue;
            }
            if (name != "signedness") {
                unified.fixed = true;
                continue;
            }

            // The parameter is a `Signedness`, whose variants are named for the two
            const auto& info{data.as<types::integer>()};
            TRY(c_.require_fields(*entry.owner, at, declared));
            const auto en{declared.get_data().as_opt<types::enum_t>()};
            const auto n{c_.nominal_of(declared)};
            if (!en || !n) { return false; }
            const auto wanted{info.is_signed ? "signed" : "unsigned"};
            const auto variant{std::ranges::find(en->variant_names, wanted)};
            if (variant == en->variant_names.end()) { return false; }
            const auto index{static_cast<usize>(variant - en->variant_names.begin())};
            if (!bind(*k, intern_int(c_.constants(), n->enum_values[index], declared))) {
                return false;
            }
        }
        return true;
    }
    default: unified.fixed = true; return true;
    }
}

namespace {

// The type whose impls a `mut` view of a nominal type or a reference to one has
[[nodiscard]] auto impl_subject(compilation& comp, types::type& target) -> types::type& {
    auto* subject{&target};
    while (true) {
        if (const auto n{comp.nominal_of(*subject)}; n && n->type.get() != subject) {
            subject = n->type.get();
            continue;
        }
        // A `mut` or `volatile` view of a builtin type is that type, as a borrowed element is
        if (auto& plain{*comp.ctx().pool.value_type(*subject)}; &plain != subject) {
            subject = &plain;
            continue;
        }
        const auto pointee{subject->get_kind() == types::type_kind::REFERENCE
                               ? types::pointee_of(*subject)
                               : stdx::none};
        if (!pointee) { return *subject; }
        subject = pointee.raw();
    }
}

} // namespace

auto comp::impls::subject_of(types::type& target) -> types::type& {
    return impl_subject(c_, target);
}

auto comp::impls::declares(types::type& target, std::string_view name) -> bool {
    const auto n{c_.nominal_of(target)};
    return n && comp::conformance::declared_in(*n, name);
}

auto comp::impls::block_of(const impl_entry& entry) -> stdx::option<const namespace_info&> {
    if (entry.met_by_type) { return stdx::none; }
    return entry.owner->uir->namespace_of(entry.inst);
}

auto comp::impls::written_in(const impl_entry& entry, std::string_view name)
    -> stdx::option<decl_id> {
    const auto& m{*entry.owner->uir};
    const auto  ns{block_of(entry)};
    if (!ns) { return stdx::none; }
    const auto at{std::ranges::find_if(
        ns->decls, [&](decl_id d) { return m.string(m.decl_at(d).name) == name; })};
    return at == ns->decls.end() ? stdx::option<decl_id>{} : stdx::option<decl_id>{*at};
}

auto comp::impls::has_own(const unit& user, types::type& target, std::string_view name)
    -> result<bool> {
    if (declares(target, name)) { return true; }
    return std::ranges::any_of(TRY(impls_seen_from(user, target, name)), [&](const auto applied) {
        return !applied->interface && written_in(*applied->entry, name);
    });
}

auto comp::impls::bounds_of(impl_instance& applied) -> result<stdx::option<const bound_scope&>> {
    const auto wheres{impl_where(*applied.entry->owner->uir, applied.entry->inst)};
    if (wheres.empty()) { return stdx::option<const bound_scope&>{}; }
    analyzer a{c_, *applied.entry->owner};
    enter_impl(applied, a);
    return c_.bounds_within(stdx::none, TRY(where{a}.held_bounds(wheres)));
}

auto comp::impls::impls_seen_from(const unit& user, types::type& target, std::string_view name)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    auto found{TRY(impls_naming(target, name))};
    if (c_.prog_.roots.size() > 1) {
        std::erase_if(found, [&](const auto applied) {
            return !c_.share_program(user, *applied->entry->owner);
        });
    }

    // A program's own interface keeps a name the prelude gives a kind of type, as `add` on numbers
    const auto given_all{[&](const impl_instance& applied) {
        return applied.interface && is_blanket(*applied.entry) &&
               c_.is_prelude_source(*applied.entry->owner);
    }};
    const auto alike{[&](const impl_instance& a, const impl_instance& b) {
        const auto x{c_.nominal_of(*a.interface)};
        const auto y{c_.nominal_of(*b.interface)};
        return x && y && x->owner == y->owner && x->inst == y->inst;
    }};
    const auto all{found};
    std::erase_if(found, [&](const auto applied) {
        return given_all(*applied) && std::ranges::any_of(all, [&](const auto other) {
                   return other->interface && !given_all(*other) && !alike(*applied, *other);
               });
    });
    return found;
}

auto comp::impls::given_by_bounds(const unit&                                  user,
                                  types::type&                                 subject,
                                  gsl::span<const gsl::not_null<types::type*>> bounds,
                                  std::string_view                             name)
    -> result<std::vector<gsl::not_null<types::type*>>> {
    std::vector<gsl::not_null<types::type*>> given;
    if (bounds.empty()) { return given; }
    for (const auto applied : TRY(impls_seen_from(user, subject, name))) {
        if (!applied->interface || !is_blanket(*applied->entry)) { continue; }
        // What a condition asks isn't something the bounds say
        const auto wheres{impl_where(*applied->entry->owner->uir, applied->entry->inst)};
        if (wheres.empty() || std::ranges::any_of(wheres, [](const where_check& item) {
                return item.subject.empty();
            })) {
            continue;
        }
        const auto asked{TRY(bounds_of(*applied))};
        if (asked && std::ranges::all_of(asked->bounds, [&](const held_bound& held) {
                return &subject_of(*held.subject) == &subject &&
                       std::ranges::contains(bounds,
                                             gsl::not_null{&types::bound_interface(*held.iface)});
            })) {
            given.emplace_back(&types::bound_interface(*applied->interface));
        }
    }
    return given;
}

auto comp::impls::has_open_impls(const unit& user, types::type& target) -> result<bool> {
    auto& subject{impl_subject(c_, target)};
    DISCARD(TRY(match_impls(subject)));
    return std::ranges::any_of(c_.bound_entries_, [&](const auto entry) {
        return (c_.prog_.roots.size() <= 1 || c_.share_program(user, *entry->owner)) &&
               c_.interface_bound_.contains(impl_key{.entry = entry, .target = &subject});
    });
}

auto comp::impls::has_impls(const unit& user, types::type& target) -> result<bool> {
    auto&      subject{impl_subject(c_, target)};
    const auto matched{TRY(match_impls(subject))};
    for (usize i{0}; i < matched->groups.size(); ++i) {
        const auto held{TRY(settle_impls(subject, matched->groups[i]))};
        if (std::ranges::any_of(held, [&](const auto applied) {
                return c_.prog_.roots.size() <= 1 || c_.share_program(user, *applied->entry->owner);
            })) {
            return true;
        }
    }
    return false;
}

auto comp::impls::impl_interfaces(types::type& target)
    -> result<std::vector<gsl::not_null<types::type*>>> {
    const auto                               matched{TRY(match_impls(impl_subject(c_, target)))};
    std::vector<gsl::not_null<types::type*>> interfaces;
    for (const auto& group : matched->groups) {
        if (group.interface) { interfaces.emplace_back(group.interface.raw()); }
    }
    return interfaces;
}

auto comp::impls::is_blanket(const impl_entry& entry) -> bool {
    return blanket_param(*entry.owner->uir, entry.inst).has_value();
}

auto comp::impls::is_for_any(const instance& fn) -> bool {
    if (!fn.impl) { return false; }
    const auto& entry{*fn.impl->entry};
    if (blanket_param(*entry.owner->uir, entry.inst)) { return true; }
    const auto iface{fn.impl->interface ? c_.nominal_of(*fn.impl->interface) : stdx::none};
    if (!iface || iface->owner.get() != fn.owner.get()) { return false; }
    const auto space{iface->owner->uir->namespace_of(iface->inst)};
    return space && std::ranges::contains(space->decls, fn.decl);
}

auto comp::impls::written_for(types::type& target, types::type& iface) -> result<bool> {
    for (const auto& group : TRY(match_impls(impl_subject(c_, target)))->groups) {
        if (group.interface.raw() != &iface) { continue; }
        const bool named{std::ranges::any_of(group.matched, [](const auto matched) {
            const auto& entry{*matched->entry};
            return !blanket_param(*entry.owner->uir, entry.inst);
        })};
        if (named) { return true; }
    }
    return false;
}

auto comp::impls::applied_impl(const impl_entry& entry, types::type& target)
    -> result<stdx::option<impl_instance&>> {
    const auto found{TRY(chosen_impls(target, [&](const impl_group& group) {
        return std::ranges::any_of(
            group.matched, [&](const auto matched) { return matched->entry.get() == &entry; });
    }))};
    for (const auto applied : found) {
        if (applied->entry.get() == &entry) { return stdx::option<impl_instance&>{*applied}; }
    }
    return stdx::option<impl_instance&>{};
}

auto compilation::impls_of(types::type& target)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    return comp::impls{*this}.chosen_impls(target, [](const impl_group&) { return true; });
}

auto compilation::impls_of(types::type& target, types::type& iface)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    return comp::impls{*this}.chosen_impls(target, [&](const impl_group& group) {
        return group.interface && &*group.interface == &iface;
    });
}

auto comp::impls::impls_naming(types::type& target, std::string_view name)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    return chosen_impls(target, [&](const impl_group& group) { return group_names(group, name); });
}

auto comp::impls::group_names(const impl_group& group, std::string_view name) -> bool {
    if (const auto iface{group.interface ? c_.nominal_of(*group.interface) : stdx::none};
        iface && interface_names(*iface, name)) {
        return true;
    }
    return std::ranges::any_of(group.matched, [&](const auto matched) {
        return written_in(*matched->entry, name).has_value();
    });
}

auto comp::impls::interface_names(const nominal& iface, std::string_view name) -> bool {
    const auto [known, fresh]{c_.interface_names_.try_emplace(&iface)};
    if (fresh) {
        // Its associated types and constants, then its methods
        const auto&   m{*iface.owner->uir};
        record_reader rec{m, m.data_of(iface.inst).pl.extra};
        for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
        rec.skip_body();
        std::vector<std::string_view> names;
        for (u32 list{0}; list < 2; ++list) {
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                names.emplace_back(rec.str_field());
                rec.skip_body().skip_body();
            }
        }
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            names.emplace_back(rec.str_field());
            rec.skip_u32().skip_body().skip_body();
        }
        known->second = std::move(names);
    }
    return std::ranges::contains(known->second, name);
}

auto comp::impls::chosen_impls(types::type& target, const impl_choice& chosen)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    auto&      subject{impl_subject(c_, target)};
    const auto matched{TRY(match_impls(subject))};

    // An index lists every impl a type has, and the inherent ones report what they redeclare
    std::vector<std::vector<gsl::not_null<impl_instance*>>> taken;
    for (usize i{0}, count{matched->groups.size()}; i < count; ++i) {
        auto&      group{matched->groups[i]};
        const bool wanted{chosen(group)};
        if (!wanted && !c_.opts_.index && group.interface) { continue; }
        auto held{TRY(settle_impls(subject, group))};
        if (wanted && !held.empty()) { taken.emplace_back(std::move(held)); }
    }

    std::vector<gsl::not_null<impl_instance*>> found;
    if (taken.empty()) { return found; }
    for (const auto applied : matched->order) {
        for (const auto& held : taken) {
            if (std::ranges::contains(held, applied)) { found.emplace_back(applied); }
        }
    }
    // What a derive or the type's own methods bring comes after the impls that were written
    for (const auto& held : taken) {
        for (const auto applied : held) {
            const auto& entry{*applied->entry};
            if (entry.derived_as || entry.met_by_type) { found.emplace_back(applied); }
        }
    }
    return found;
}

auto comp::impls::match_impls(types::type& target) -> result<gsl::not_null<matched_impls*>> {
    // Matching visits every impl in the program, so a list matched in full is kept
    if (const auto known{c_.matched_impls_.find(&target)};
        known != c_.matched_impls_.end() && known->second->among == c_.impls_.size()) {
        return known->second;
    }
    const auto unresolved_before{c_.unresolved_impls_};

    auto&      matched{*c_.arena_.make<matched_impls>(matched_impls{.among = c_.impls_.size()})};
    const auto own{own_derives(target)};
    const auto entry_at{[&](usize i) -> const impl_entry& {
        return i < matched.among ? *c_.impls_[i] : *own[i - matched.among];
    }};
    const auto group_of{[&](stdx::option<types::type&> iface) -> impl_group& {
        for (auto& group : matched.groups) {
            if (group.interface.raw() == iface.raw()) { return group; }
        }
        return matched.groups.emplace_back(impl_group{.interface = iface});
    }};
    for (usize i{0}; i < matched.among + own.size(); ++i) {
        const auto found{TRY(match_impl(entry_at(i), target))};
        if (!found) { continue; }
        group_of(found->interface).matched.emplace_back(found.raw());
        matched.order.emplace_back(found.raw());
    }

    // A derive brings along every interface its interface requires, but nothing gives a `!I`
    const auto bring_along{
        [&](nominal& iface, std::vector<gsl::not_null<types::type*>>& required) -> void {
            for (const auto& more : comp::conformance{c_}.requirements_for(iface, target)) {
                if (types::negated_interface(*more.type)) { continue; }
                const gsl::not_null next{&types::bound_interface(*more.type)};
                if (!std::ranges::contains(required, next)) { required.emplace_back(next); }
            }
        }};
    for (usize i{0}; i < matched.among + own.size(); ++i) {
        const auto& entry{entry_at(i)};
        if (!c_.derived_matches_.contains(impl_key{.entry = &entry, .target = &target})) {
            continue;
        }
        const auto iface{TRY(impl_interface(entry, {}, target))};
        if (!iface) { continue; }
        std::vector<gsl::not_null<types::type*>> required;
        if (const auto n{c_.nominal_of(*iface)}) { bring_along(*n, required); }
        for (usize k{0}; k < required.size(); ++k) {
            auto& wanted{*required[k]};
            if (const auto n{c_.nominal_of(wanted)}) { bring_along(*n, required); }
            group_of(wanted).derives.emplace_back(&entry);
        }
    }

    // A list an impl was held back from, by resolving or by being matched itself, isn't final
    const bool held_back{
        c_.unresolved_impls_ != unresolved_before ||
        std::ranges::contains(c_.matching_targets_, gsl::not_null{&std::as_const(target)})};
    if (!held_back) { c_.matched_impls_.insert_or_assign(&target, &matched); }
    return gsl::not_null{&matched};
}

auto comp::impls::own_derives(types::type& target)
    -> std::vector<gsl::not_null<const impl_entry*>> {
    if (const auto known{c_.own_derives_.find(&target)}; known != c_.own_derives_.end()) {
        return known->second;
    }
    std::vector<gsl::not_null<const impl_entry*>> made;
    const auto                                    n{c_.nominal_of(target)};
    const auto                                    kind{target.get_kind()};
    const bool declares{kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
                        kind == types::type_kind::ENUM || kind == types::type_kind::OPAQUE};
    if (!n || n->synthesized || !declares) { return made; }

    const auto& m{*n->owner->uir};
    for (const auto inst : aggregate_derives(m, n->inst)) {
        made.emplace_back(c_.arena_.make<impl_entry>(impl_entry{
            .owner       = n->owner,
            .decl        = n->declaring_decl.value_or(m.root_namespace().decls.front()),
            .inst        = inst,
            .derived_for = target,
        }));
    }
    c_.own_derives_.emplace(&target, made);
    return made;
}

auto comp::impls::settle_impls(types::type& target, impl_group& group)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    if (group.settled) {
        const impl_group_key key{.target = &target, .interface = group.interface};
        if (!c_.dropped_checks_.empty() && c_.dropped_checks_.erase(key) != 0) {
            auto found{group.held};
            if (group.denied) { found.emplace_back(group.denied.get()); }
            check_held(target, group.interface, found);
        }
        return group.held;
    }

    // An impl whose `where` clause asks for this interface again is answered without that impl
    const bool nested{std::exchange(group.settling, true)};
    const auto done{gsl::finally([&] { group.settling = nested; })};

    std::vector<gsl::not_null<impl_instance*>> found;
    for (usize i{0}; i < group.matched.size(); ++i) {
        const auto matched{group.matched[i]};
        if (TRY(impl_holds(*matched))) { found.emplace_back(matched); }
    }
    for (usize i{0}; i < group.derives.size() && found.empty(); ++i) {
        TRY(apply_impl(derived_requirement(*group.derives[i], *group.interface), target, found));
    }

    // A derive of an interface the type also implements by hand gives way to the hand-written impl
    std::erase_if(found, [&](const auto applied) {
        if (!is_derived(*applied->entry) || applied->entry->derived_as) { return false; }
        const bool by_hand{std::ranges::any_of(found, [&](const auto other) {
            return other != applied && !is_derived(*other->entry) && !other->entry->negative;
        })};
        if (!by_hand) { return false; }
        const auto& u{*applied->entry->owner};
        const auto  shape{shape_of(*u.uir, applied->entry->inst)};
        DISCARD(
            c_.report(u,
                      shape.interface.empty() ? u.uir->src_of(applied->entry->inst)
                                              : u.uir->src_of(shape.interface.back()),
                      sema::error::DUPLICATE_IMPL,
                      fmt::format("`{}` already implements `{}` by hand; drop it from the derive",
                                  c_.ctx_.type_display_name(target),
                                  c_.ctx_.type_display_name(*applied->interface))));
        c_.impl_instances_.insert_or_assign(impl_key{.entry = applied->entry, .target = &target},
                                            stdx::none);
        return true;
    });

    // An impl gives way to one of its interface covering fewer types
    if (group.interface) {
        std::erase_if(found, [&](const auto applied) {
            const bool specific{std::ranges::any_of(found, [&](const auto other) {
                return other != applied && c_.more_specific(*other->entry, *applied->entry);
            })};
            if (!specific) { return false; }
            c_.impl_instances_.insert_or_assign(
                impl_key{.entry = applied->entry, .target = &target}, stdx::none);
            return true;
        });
    }
    // While a method's own signature asks for the interface, the blanket impl still answers
    if (group.interface && !nested) { yield_to_own(target, found); }
    // A negative impl left standing says the type never implements the interface
    const auto negative{[](const auto applied) { return applied->entry->negative; }};
    const auto denial{std::ranges::find_if(found, negative)};
    const auto denied{denial == found.end() ? stdx::option<impl_instance&>{}
                                            : stdx::option<impl_instance&>{**denial}};
    auto       held{found};
    if (denied) { held.clear(); }
    if (nested) { return held; }

    if (!found.empty()) { check_held(target, group.interface, found); }
    group.held    = held;
    group.denied  = denied;
    group.settled = true;
    return held;
}

auto comp::impls::check_held(types::type&                                   target,
                             stdx::option<types::type&>                     iface,
                             gsl::span<const gsl::not_null<impl_instance*>> held) -> void {
    const auto before{c_.diagnostics_.size()};
    comp::conformance{c_}.check_impls(target, iface, held);
    if (c_.speculating() && c_.diagnostics_.size() != before) {
        c_.failed_checks_.emplace_back<impl_group_key>({.target = &target, .interface = iface});
    }
}

auto comp::impls::yield_to_own(types::type&                                target,
                               std::vector<gsl::not_null<impl_instance*>>& found) -> void {
    for (auto& applied : found) {
        const auto& entry{*applied->entry};
        if (entry.negative || !blanket_param(*entry.owner->uir, entry.inst) ||
            !comp::conformance{c_}.met_by_own_methods(*applied)) {
            continue;
        }
        const impl_key key{.entry = &entry, .target = &target};
        auto&          given{*c_.arena_.make<impl_entry>(entry)};
        given.met_by_type = true;
        applied           = c_.arena_.make<impl_instance>(impl_instance{
            .entry     = &given,
            .target    = &target,
            .params    = applied->params,
            .interface = applied->interface,
            .prefix    = applied->prefix,
        });
        c_.impl_instances_.insert_or_assign(key, stdx::none);
    }
}

auto comp::impls::impl_for(types::type& target, types::type& iface)
    -> result<stdx::option<impl_instance&>> {
    // As `impls_of` does, a `mut` view and a reference have their type's impls
    if (auto& subject{impl_subject(c_, target)}; &subject != &target) {
        return impl_for(subject, iface);
    }

    if (const auto found{TRY(c_.impls_of(target, iface))}; !found.empty()) {
        return stdx::option<impl_instance&>{*found.front()};
    }
    const auto bound{TRY(interface_bound_impl(target, iface))};
    if (bound && bound->entry->negative) { return stdx::option<impl_instance&>{}; }
    return bound;
}

auto comp::impls::named_interface(analyzer&                a,
                                  const impl_entry&        entry,
                                  gsl::span<const inst_id> body,
                                  const target_reader&     target,
                                  const source& src) -> result<gsl::not_null<types::type*>> {
    if (!is_derived(entry)) { return a.eval_type(body, src); }
    const auto named{TRY(a.eval_comptime(body))};
    const auto ctor{named.as_opt<generic_ref>()};
    if (!ctor) { return a.denoted_type(named, src); }
    return made_from(a, *ctor->fn, *TRY(target()), src);
}

auto comp::impls::made_from(analyzer& a, generic_fn& ctor, types::type& of, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto scope{a.comptime_scope()};
    const auto made{
        TRY(a.call_generic(ctor, {call_arg{.value = operand{a.interned_type(of)}}}, src, src))};
    return a.denoted_type(made, src);
}

auto comp::impls::wanted_of_field(types::type& iface, types::type& target, types::type& field)
    -> result<gsl::not_null<types::type*>> {
    // `Add(V)` for a `V` adds each field to its own kind, so an `f32` in it needs `Add(f32)`
    const auto n{c_.nominal_of(iface)};
    if (!n || !n->creator || n->creator->bindings.size() != 1) { return &iface; }
    const auto& given{n->creator->bindings.front().value};
    if (!given || !c_.constants().is_type(*given) || &c_.constants().type_at(*given) != &target) {
        return &iface;
    }
    const auto& owner{*n->creator->owner};
    const auto& d{owner.uir->decl_at(n->creator->decl)};
    if (!d.node) { return &iface; }
    const auto made{TRY(comp::decls{c_}.analyze_decl(owner, n->creator->decl, *d.node))};
    const auto ctor{made.as_opt<generic_ref>()};
    if (!ctor) { return &iface; }
    analyzer a{c_, owner};
    return made_from(a, *ctor->fn, field, owner.uir->src_of(n->inst));
}

auto comp::impls::targets_of(types::type& iface)
    -> result<std::vector<gsl::not_null<types::type*>>> {
    std::vector<gsl::not_null<types::type*>> found;
    const auto                               wanted{c_.nominal_of(iface)};
    if (!wanted || !wanted->creator) { return found; }
    // Evaluating one may add impls, so each is reached by its place
    for (usize i{0}; i < c_.impls_.size(); ++i) {
        const auto& entry{*c_.impls_[i]};
        if (entry.negative || is_derived(entry) || c_.broken_impls_.contains(&entry)) { continue; }
        const auto& m{*entry.owner->uir};
        const auto  shape{shape_of(m, entry.inst)};
        const auto  pattern{yielded_inst(m, shape.interface)};
        // One with no parameters is for a type of its own, however its interface is named
        if (shape.params.empty()) {
            // One still being read, as by the constant that names it, isn't known to be the one
            const auto before{c_.speculate()};
            const auto named{impl_interface(entry)};
            if (!named) { c_.abandon(before); }
            if (!named || !*named || named->raw() != &iface) { continue; }
            analyzer            a{c_, *entry.owner};
            const gsl::not_null target{TRY(a.eval_type(shape.target, m.src_of(entry.inst))).get()};
            if (!std::ranges::contains(found, target)) { found.emplace_back(target); }
            continue;
        }
        const bool calls{
            pattern && (m.tag_of(*pattern) == tag::call || m.tag_of(*pattern) == tag::field_call)};
        if (!calls) { continue; }

        // What the interface doesn't name, nothing here can tell
        impl_unification unified{.bound =
                                     std::vector<stdx::option<ip::index>>(shape.params.size())};
        if (!TRY(unify_impl_target(entry, shape.params, *pattern, iface, unified)) ||
            std::ranges::any_of(unified.bound, [](const auto& v) { return !v.has_value(); })) {
            continue;
        }
        analyzer a{c_, *entry.owner};
        for (usize k{0}; k < shape.params.size(); ++k) {
            bind_impl_param(a, m, shape.params[k], *unified.bound[k]);
        }
        // A target whose constructor refuses these is only not the one
        const auto before{c_.speculate()};
        const auto target{a.eval_type(shape.target, m.src_of(entry.inst))};
        if (!target) {
            c_.abandon(before);
            continue;
        }
        if (!std::ranges::contains(found, *target)) { found.emplace_back(*target); }
    }
    return found;
}

auto comp::impls::denial_for(types::type& target, types::type& iface)
    -> result<stdx::option<impl_instance&>> {
    if (auto& subject{impl_subject(c_, target)}; &subject != &target) {
        return denial_for(subject, iface);
    }

    // Asking for the interface's impls settles its group, which keeps the denial it found
    if (!TRY(c_.impls_of(target, iface)).empty()) { return stdx::option<impl_instance&>{}; }
    for (const auto& group : TRY(match_impls(target))->groups) {
        if (group.interface.raw() == &iface && group.denied) { return group.denied; }
    }
    const auto bound{TRY(interface_bound_impl(target, iface))};
    if (bound && bound->entry->negative) { return bound; }
    return stdx::option<impl_instance&>{};
}

auto comp::impls::interface_bound_impl(types::type& target, types::type& iface)
    -> result<stdx::option<impl_instance&>> {
    std::vector<gsl::not_null<impl_instance*>> found;
    // Asking whether one holds may match more of them, so each is reached by its place
    for (usize i{0}; i < c_.bound_entries_.size(); ++i) {
        const auto& entry{*c_.bound_entries_[i]};
        if (!c_.interface_bound_.contains(impl_key{.entry = &entry, .target = &target})) {
            continue;
        }
        TRY(apply_impl(entry, target, found, iface));
    }
    for (const auto applied : found) {
        const bool beaten{std::ranges::any_of(found, [&](const auto other) {
            return other != applied && c_.more_specific(*other->entry, *applied->entry);
        })};
        if (beaten) { continue; }
        check_held(target, iface, {&applied, 1});
        return stdx::option<impl_instance&>{*applied};
    }
    return stdx::option<impl_instance&>{};
}

auto comp::impls::unify_patterns(types::type&      a,
                                 types::type&      b,
                                 const type_set_t& vars,
                                 var_vec_t&        bound) -> bool {
    pair_stack open;
    return unify_patterns(a, b, vars, bound, open);
}

auto comp::impls::unify_patterns(types::type&      a,
                                 types::type&      b,
                                 const type_set_t& vars,
                                 var_vec_t&        bound,
                                 pair_stack&       open) -> bool {
    // What a stand-in is bound to, through stand-ins bound to stand-ins; none when they loop
    const auto resolved{[&](types::type* t) -> stdx::option<types::type&> {
        type_set_t seen;
        while (t->get_kind() == types::type_kind::STAND_IN) {
            if (!seen.insert(t).second) { return stdx::none; }
            const auto at{std::ranges::find(bound, t, [](const auto& b) { return b.first; })};
            if (at == bound.end()) { break; }
            t = at->second;
        }
        return *t;
    }};
    const auto left{resolved(&a)};
    const auto right{resolved(&b)};
    if (!left || !right) { return false; }
    auto* x{&*left};
    auto* y{&*right};
    if (x == y) { return true; }

    // A pair met again while it's still being unified is a binding holding its own stand-in
    const auto pair{
        std::pair<gsl::not_null<const types::type*>, gsl::not_null<const types::type*>>{x, y}};
    if (std::ranges::contains(open, pair)) { return false; }
    open.emplace_back(pair);
    const auto closes{gsl::finally([&] { open.pop_back(); })};
    if (vars.contains(x)) { return bind_stand_in(*x, *y, vars, bound); }
    if (vars.contains(y)) { return bind_stand_in(*y, *x, vars, bound); }
    if (x->get_kind() != y->get_kind()) { return false; }

    // Two instances of one ctor meet where each argument does; an unknown value meets any
    const auto nx{c_.nominal_of(*x)};
    const auto ny{c_.nominal_of(*y)};
    if (nx || ny) {
        if (!nx || !ny || !nx->creator || !ny->creator) { return false; }
        const auto& cx{*nx->creator};
        const auto& cy{*ny->creator};
        if (cx.owner.get() != cy.owner.get() || cx.decl != cy.decl ||
            cx.bindings.size() != cy.bindings.size()) {
            return false;
        }
        for (usize j{0}; j < cx.bindings.size(); ++j) {
            const auto vx{cx.bindings[j].value};
            const auto vy{cy.bindings[j].value};
            if (!vx || !vy || *vx == *vy) { continue; }
            const auto& pool{c_.constants()};
            if (pool.is_type(*vx) && pool.is_type(*vy)) {
                if (!unify_patterns(pool.type_at(*vx), pool.type_at(*vy), vars, bound, open)) {
                    return false;
                }
                continue;
            }
            if (known_is<ip::undefined_value>(pool, *vx) ||
                known_is<ip::undefined_value>(pool, *vy)) {
                continue;
            }
            return false;
        }
        return true;
    }

    // Pointers, slices, arrays and vectors meet where their element types do
    if (x->get_key().get_mut() != y->get_key().get_mut()) { return false; }
    const auto& dx{x->get_data()};
    const auto& dy{y->get_data()};
    if (const auto px{dx.as_opt<types::pointer>()}) {
        return unify_patterns(
            px->underlying, dy.as<types::pointer>().underlying, vars, bound, open);
    }
    if (const auto rx{dx.as_opt<types::reference>()}) {
        return unify_patterns(
            rx->underlying, dy.as<types::reference>().underlying, vars, bound, open);
    }
    if (const auto sx{dx.as_opt<types::slice>()}) {
        const auto& sy{dy.as<types::slice>()};
        return sx->null_terminated == sy.null_terminated &&
               unify_patterns(sx->underlying, sy.underlying, vars, bound, open);
    }
    if (const auto ax{dx.as_opt<types::array>()}) {
        const auto& ay{dy.as<types::array>()};
        return ax->len == ay.len && ax->null_terminated == ay.null_terminated &&
               unify_patterns(ax->underlying, ay.underlying, vars, bound, open);
    }
    if (const auto vx{dx.as_opt<types::vector>()}) {
        const auto& vy{dy.as<types::vector>()};
        return vx->len == vy.len &&
               unify_patterns(vx->underlying, vy.underlying, vars, bound, open);
    }
    return false;
}

auto comp::impls::bind_stand_in(types::type&      stand_in,
                                types::type&      to,
                                const type_set_t& vars,
                                var_vec_t&        bound) -> bool {
    // No type holds itself, so `T` never stands for a `Vec(T)`, whatever it is reached through
    comp::left_out                           parts{c_};
    std::vector<gsl::not_null<types::type*>> pending{&to};
    type_set_t                               seen;
    const bool same{c_.ctx_.pool.value_type(stand_in) == c_.ctx_.pool.value_type(to)};
    while (!same && !pending.empty()) {
        auto& held{*pending.back()};
        pending.pop_back();
        if (parts.mentions(held, stand_in.get_ip_index())) { return false; }
        for (const auto& [var, stands_for] : bound) {
            if (vars.contains(var) && !seen.contains(var) &&
                parts.mentions(held, var->get_ip_index())) {
                seen.insert(var);
                pending.emplace_back(stands_for);
            }
        }
    }
    bound.emplace_back(&stand_in, &to);
    return true;
}

auto comp::impls::makes_own_argument(const impl_entry& entry) -> bool {
    const auto pattern{
        std::ranges::find_if(c_.impl_patterns_, [&](const auto& p) { return p.entry == &entry; })};
    if (pattern == c_.impl_patterns_.end()) { return false; }
    const auto iface{c_.nominal_of(*pattern->iface)};
    if (!iface || !iface->creator) { return false; }
    return std::ranges::any_of(iface->creator->bindings, [&](const auto& binding) {
        if (!binding.value || !c_.constants().is_type(*binding.value)) { return false; }
        auto&      made{c_.constants().type_at(*binding.value)};
        const auto n{c_.nominal_of(made)};
        return n && n->owner == entry.owner &&
               comp::left_out{c_}.mentions(made, pattern->target->get_ip_index());
    });
}

auto comp::impls::contradiction_in(gsl::span<const gsl::not_null<types::type*>> bounds,
                                   const unit& owner) -> result<stdx::option<disjoint_proof>> {
    for (const auto bound : bounds) {
        const auto never{types::negated_interface(*bound)};
        if (never && std::ranges::contains(bounds, gsl::not_null{never.get()})) {
            return stdx::option<disjoint_proof>{disjoint_proof{.interface = never.get()}};
        }
    }

    // A stand-in with every bound is what a type meeting them all would look like to an impl
    auto& probe{comp::bounded_bodies{c_}.make_stand_in(owner, "T", "impl")};
    auto& held{comp::bounded_bodies{c_}.stand_in_of(probe)->bounds};
    held.assign(bounds.begin(), bounds.end());
    for (const auto bound : bounds) {
        if (bound->get_kind() != types::type_kind::INTERFACE) { continue; }
        if (const auto by{TRY(denial_for(probe, *bound))}) {
            return stdx::option<disjoint_proof>{
                disjoint_proof{.interface = bound, .by = *by->entry}};
        }
    }
    return stdx::option<disjoint_proof>{};
}

auto comp::impls::disjoint_by_bounds(const impl_pattern& first, const impl_pattern& second)
    -> result<stdx::option<disjoint_proof>> {
    auto vars{first.vars};
    vars.insert(second.vars.begin(), second.vars.end());
    var_vec_t bound;
    if (!unify_patterns(*first.target, *second.target, vars, bound) ||
        !unify_patterns(*first.iface, *second.iface, vars, bound)) {
        return stdx::option<disjoint_proof>{};
    }

    // What a stand-in stands for once the patterns meet, through the stand-ins it was bound to
    const auto met{[&](gsl::not_null<const types::type*> var) -> stdx::option<types::type&> {
        type_set_t                 seen;
        stdx::option<types::type&> at;
        for (auto next{var};;) {
            if (!seen.insert(next).second) { return stdx::none; }
            const auto binding{
                std::ranges::find(bound, next, [](const auto& b) { return b.first; })};
            if (binding == bound.end()) { return at; }
            at   = *binding->second;
            next = gsl::not_null<const types::type*>{binding->second.get()};
        }
    }};

    // Stand-ins that meet stand for one type, which has every bound either impl puts on them
    struct joined {
        gsl::not_null<const types::type*> of;
        // The type itself when the stand-ins were bound to one, which a real type's impls answer
        stdx::option<types::type&>               bound_to{};
        std::vector<gsl::not_null<types::type*>> bounds{};
    };
    std::vector<joined> classes;
    for (const auto var : vars) {
        const auto info{comp::bounded_bodies{c_}.stand_in_of(*var)};
        if (!info) { continue; }
        const auto                              found{met(var)};
        const gsl::not_null<const types::type*> of{found ? found.raw() : var.get()};
        auto                                    at{std::ranges::find(classes, of, &joined::of)};
        if (at == classes.end()) {
            classes.emplace_back<joined>({.of = of, .bound_to = found});
            at = std::prev(classes.end());
        }
        for (const auto each : info->bounds) {
            if (!std::ranges::contains(at->bounds, each)) { at->bounds.emplace_back(each); }
        }
    }

    for (const auto& each : classes) {
        if (comp::bounded_bodies{c_}.stand_in_of(*each.of)) {
            if (auto proof{TRY(contradiction_in(each.bounds, *first.entry->owner))}) {
                return proof;
            }
            continue;
        }

        // A real type answers each bound itself, and one built from a stand-in can't be asked
        if (!each.bound_to || comp::bounded_bodies{c_}.stand_in_within(*each.bound_to)) {
            continue;
        }
        auto& real{*each.bound_to};
        for (const auto wanted : each.bounds) {
            if (const auto never{types::negated_interface(*wanted)}) {
                if (TRY(comp::conformance{c_}.implements(real, *never))) {
                    return stdx::option<disjoint_proof>{disjoint_proof{.interface = never.get()}};
                }
                continue;
            }
            if (const auto denied{TRY(comp::conformance{c_}.denial_of(real, *wanted))}) {
                return stdx::option<disjoint_proof>{
                    disjoint_proof{.interface = denied->interface, .by = *denied->by->entry}};
            }

            // A type that isn't copied never will be, with no impl needed to say so
            if (comp::markers{c_}.is_copy(*wanted) &&
                !TRY(comp::markers{c_}.holds(real, *wanted))) {
                return stdx::option<disjoint_proof>{disjoint_proof{.interface = wanted}};
            }
        }
    }
    return stdx::option<disjoint_proof>{};
}

auto comp::impls::check_impl_coherence() -> void {
    using pattern = impl_pattern;
    struct conflict {
        gsl::not_null<const impl_entry*> later;
        gsl::not_null<const impl_entry*> earlier;
        bool                             same;
        // One implements the interface and the other says its types never do
        bool opposed;
        // The negative impl that would keep the two apart, when each bounds its types by one thing
        stdx::option<std::string> remedy{};
    };
    std::vector<conflict> conflicts;
    // The impls of interfaces only the compiler answers, and whether each is of `Copy`
    std::vector<std::pair<gsl::not_null<const impl_entry*>, bool>> answered_impls;
    // Each impl of a conversion a program writes, and what it is for
    std::vector<conversion_impl> conversion_impls;
    // Each impl of `Drop`, and what it is for
    std::vector<std::pair<gsl::not_null<const impl_entry*>, gsl::not_null<const types::type*>>>
        drop_impls;

    // A layer builds the patterns of its own impls and compares them with every other
    if (c_.impls_.size() == c_.inherited_impls_) { return; }
    comp::bounded_bodies{c_}.run_bounded_check([&] {
        auto&                                                          patterns{c_.impl_patterns_};
        ankerl::unordered_dense::set<gsl::not_null<const impl_entry*>> fresh;
        for (usize at{c_.inherited_impls_}; at < c_.impls_.size(); ++at) {
            const auto entry{c_.impls_[at]};
            if (entry->derived_as || c_.broken_impls_.contains(entry)) { continue; }
            const auto& u{*entry->owner};
            const auto& m{*u.uir};
            const auto  shape{shape_of(m, entry->inst)};
            if (shape.interface.empty()) { continue; }
            const auto& src{m.src_of(entry->inst)};

            analyzer                                 a{c_, u};
            type_set_t                               vars;
            std::vector<gsl::not_null<types::type*>> stand_ins;
            bool                                     usable{true};
            for (const auto param : shape.params) {
                record_reader p{m, m.data_of(param).pl.extra};
                const auto    name{p.str_field()};
                const auto    type_body{p.body_field()};
                const auto    written{written_type(m, type_body)};
                if (written == well_known::type_type) {
                    auto& stand_in{comp::bounded_bodies{c_}.make_stand_in(u, name, "impl")};
                    a.bind(param, operand{stand_in.get_ip_index()});
                    vars.insert(&stand_in);
                    stand_ins.emplace_back(&stand_in);
                    continue;
                }
                if (type_body.empty() || written == well_known::auto_type) {
                    usable = false;
                    break;
                }
                const auto declared{a.signature_type(type_body, m.src_of(param))};
                if (!declared) {
                    usable = false;
                    break;
                }
                a.bind(param, operand{c_.constants().intern(ip::undefined_value{}, **declared)});
            }
            if (!usable) { continue; }
            // A target built by a bounded ctor meets its bounds through the impl's own clause
            const auto clause{bound_impl_stand_ins(a, *entry, stand_ins, false)};
            if (!clause.has_value()) { continue; }
            const auto target{a.eval_type(shape.target, src)};
            const auto iface{
                named_interface(a, *entry, shape.interface, [&] { return target; }, src)};
            if (!target || !iface || (*iface)->get_kind() != types::type_kind::INTERFACE) {
                continue;
            }
            if (comp::markers{c_}.is_answered(**iface)) {
                answered_impls.emplace_back(entry, comp::markers{c_}.is_copy(**iface));
                continue;
            }
            if (comp::drops{c_}.is_drop(**iface)) { drop_impls.emplace_back(entry, *target); }
            if (const auto as{comp::conversions{c_}.made_as(**iface)};
                as && !entry->negative && !c_.is_prelude_source(u)) {
                // A parameterized one is asked for every type its parameters stand for
                const auto already{vars.empty()
                                       ? result<bool>{false}
                                       : comp::conversions{c_}.coerces(*as->other, **target)};
                conversion_impls.emplace_back<conversion_impl>(
                    {.entry = entry, .as = *as, .target = *target, .already = already && *already});
            }
            patterns.emplace_back(pattern{
                .entry = entry, .target = *target, .iface = *iface, .vars = std::move(vars)});
            fresh.insert(entry);
        }

        // Only impls of one interface, or of one interface ctor's instances, can overlap
        const auto interface_key{[&](const pattern& p) -> std::pair<uptr, u64> {
            const auto n{c_.nominal_of(*p.iface)};
            if (n && n->creator) {
                return {reinterpret_cast<uptr>(n->creator->owner.get()),
                        u64{std::to_underlying(n->creator->decl)}};
            }
            return {reinterpret_cast<uptr>(p.iface.get()), ~u64{0}};
        }};
        std::ranges::stable_sort(patterns, std::less{}, interface_key);

        // Two impls overlap when one type and interface fits both; the one covering fewer wins
        for (usize i{0}; i < patterns.size(); ++i) {
            for (usize j{i + 1};
                 j < patterns.size() && interface_key(patterns[j]) == interface_key(patterns[i]);
                 ++j) {
                const auto& first{patterns[i]};
                const auto& second{patterns[j]};
                // A parent compared its own impls with one another
                if (!fresh.contains(first.entry) && !fresh.contains(second.entry)) { continue; }

                // A derive gives way to any impl written by hand, except one that denies it
                const bool opposed{first.entry->negative != second.entry->negative};
                const bool derives{is_derived(*first.entry) || is_derived(*second.entry)};
                if (derives && !opposed) { continue; }
                const auto meets{[&](const pattern& rigid, const pattern& open, bool both) {
                    auto vars{open.vars};
                    if (both) { vars.insert(rigid.vars.begin(), rigid.vars.end()); }
                    var_vec_t bound;
                    return unify_patterns(*rigid.target, *open.target, vars, bound) &&
                           unify_patterns(*rigid.iface, *open.iface, vars, bound);
                }};
                if (!meets(first, second, true)) { continue; }
                const bool first_within{meets(first, second, false)};
                const bool second_within{meets(second, first, false)};
                if (first_within && !second_within) {
                    c_.specific_over_.insert({first.entry.get(), second.entry.get()});
                } else if (second_within && !first_within) {
                    c_.specific_over_.insert({second.entry.get(), first.entry.get()});
                } else {
                    // Bounds no type can meet together keep two impls apart as well as patterns do
                    const auto proof{disjoint_by_bounds(first, second)};
                    if (proof && *proof) {
                        c_.disjoint_impls_.insert_or_assign({first.entry.get(), second.entry.get()},
                                                            **proof);
                        c_.disjoint_impls_.insert_or_assign({second.entry.get(), first.entry.get()},
                                                            **proof);
                        continue;
                    }

                    // Targets the impl outside the interface's module regardless of analysis order
                    const auto home{c_.nominal_of(*first.iface).transform([](const nominal& n) {
                        return n.owner.get();
                    })};
                    const bool first_away{home && first.entry->owner.get() != *home &&
                                          second.entry->owner.get() == *home};
                    // The first bound each side wrote names what would have to be exclusive
                    const auto written{[&](const pattern& p) -> stdx::option<types::type&> {
                        for (const auto var : p.vars) {
                            const auto info{comp::bounded_bodies{c_}.stand_in_of(*var)};
                            if (info && !info->written.empty()) { return *info->written.front(); }
                        }
                        return stdx::none;
                    }};
                    const auto asked{written(first)};
                    const auto other{written(second)};
                    stdx::option<std::string> remedy;
                    const bool exclusive{asked && other && asked.raw() != other.raw() &&
                                         asked->get_kind() == types::type_kind::INTERFACE &&
                                         other->get_kind() == types::type_kind::INTERFACE};
                    if (exclusive) {
                        remedy = fmt::format("; if no type implements both `{0}` and `{1}`, "
                                             "`impl(T: type) !{1} for T where T: {0} {{}}` says so "
                                             "and lets both stand",
                                             c_.ctx_.type_display_name(*asked),
                                             c_.ctx_.type_display_name(*other));
                    }
                    conflicts.emplace_back<conflict>(
                        {.later   = first_away ? first.entry : second.entry,
                         .earlier = first_away ? second.entry : first.entry,
                         .same    = first_within,
                         .opposed = opposed,
                         .remedy  = std::move(remedy)});
                }
            }
        }
    });

    for (const auto& [entry, target] : drop_impls) { comp::drops{c_}.check_impl(*entry, *target); }
    for (const auto& written : conversion_impls) { check_conversion_impl(written); }
    for (const auto& [entry, copies] : answered_impls) {
        const auto& u{*entry->owner};
        if (!copies) {
            DISCARD(c_.report(u,
                              u.uir->src_of(entry->inst),
                              sema::error::ILLEGAL_DROP_IMPL,
                              "The compiler answers this from what a type is; implement `Drop` to "
                              "give it something to release, or mark it `@[must_release]`"));
            continue;
        }
        DISCARD(c_.report(
            u,
            u.uir->src_of(entry->inst),
            sema::error::ILLEGAL_COPY_IMPL,
            entry->negative
                ? std::string{"no impl says a type is never copied: mark the type "
                              "`@[move_only]` where it is declared"}
                : std::string{"no impl makes a type `Copy`: the compiler answers it from what "
                              "the type is, and a type is copied unless it is `@[move_only]` or "
                              "`@[pinned]`, has a `mut` field, or holds a value that is"}));
    }

    for (const auto& c : conflicts) {
        c_.overlapping_.insert({c.earlier.get(), c.later.get()});
        c_.overlapping_.insert({c.later.get(), c.earlier.get()});
        const auto& u{*c.later->owner};
        const auto& first{*c.earlier->owner};
        const auto  note{
            c_.located_note(first, first.uir->src_of(c.earlier->inst), "the first impl is here")};
        if (c.opposed) {
            DISCARD(c_.report(
                u,
                u.uir->src_of(c.later->inst),
                sema::error::IMPL_CONTRADICTS_NEGATIVE,
                c.same ? std::string{"this impl and another say opposite things of the same "
                                     "types: one implements the interface, and one says they "
                                     "never do"}
                       : std::string{"this impl and another of its interface say opposite things "
                                     "of some types, and neither covers only types the other "
                                     "does; narrow one so they don't meet, or so one lies within "
                                     "the other"},
                note));
            continue;
        }
        DISCARD(c_.report(u,
                          u.uir->src_of(c.later->inst),
                          sema::error::DUPLICATE_IMPL,
                          fmt::format("{}{}",
                                      c.same ? "this impl covers the same types as another of its "
                                               "interface, so one of them must go"
                                             : "this impl and another of its interface both cover "
                                               "some types, and neither covers only types the "
                                               "other does; narrow one so they don't meet, or so "
                                               "one lies within the other",
                                      c.remedy.value_or(std::string{})),
                          note));
    }
}

auto comp::impls::check_conversion_impl(const conversion_impl& written) -> void {
    using kind = conversions::kind;
    const auto& entry{*written.entry};
    const auto& as{written.as};
    auto&       target{*written.target};
    const auto& u{*entry.owner};
    const auto  shown{[&](const types::type& t) { return c_.ctx_.type_display_name(t); }};
    const auto  report{[&](std::string message) {
        DISCARD(c_.report(u,
                          u.uir->src_of(entry.inst),
                          sema::error::ILLEGAL_CONVERSION_IMPL,
                          std::move(message)));
    }};
    if (as.what == kind::INTO || as.what == kind::TRY_INTO) {
        const bool fails{as.what == kind::TRY_INTO};
        return report(fmt::format("`{0}` comes from `{1}`; implement `{1}({2}) for {3}` instead",
                                  fails ? "TryInto" : "Into",
                                  fails ? "TryFrom" : "From",
                                  shown(target),
                                  shown(*as.other)));
    }
    if (as.what == kind::COERCES) {
        return report("The compiler answers this from what the types are; implement `From` for a "
                      "conversion of your own");
    }
    // One that holds already would leave two that could disagree
    if (as.what != kind::FROM) { return; }
    const bool open{!shape_of(*u.uir, entry.inst).params.empty()};
    const auto holds{open ? result<bool>{written.already}
                          : conversions{c_}.coerces(*as.other, target)};
    if (holds && *holds) {
        report(
            fmt::format("A '{}' is already a '{}' wherever one is wanted, so no impl may say how",
                        shown(*as.other),
                        shown(target)));
    }
}

auto comp::impls::bound_entries(const unit& user, types::type& subject, std::string_view name)
    -> result<std::array<std::vector<gsl::not_null<const impl_entry*>>, 2>> {
    DISCARD(TRY(match_impls(subject)));
    std::array<std::vector<gsl::not_null<const impl_entry*>>, 2> found;
    for (const auto entry : c_.bound_entries_) {
        const bool seen{c_.prog_.roots.size() <= 1 || c_.share_program(user, *entry->owner)};
        if (seen && !entry->negative && written_in(*entry, name) &&
            c_.interface_bound_.contains(impl_key{.entry = entry, .target = &subject})) {
            found[c_.is_prelude_source(*entry->owner) ? 1 : 0].emplace_back(entry);
        }
    }
    return found;
}

auto comp::impls::interface_bound_method(const unit&                user,
                                         types::type&               owner,
                                         std::string_view           name,
                                         stdx::option<types::type&> like) -> result<bound_method> {
    using made_by = std::pair<const unit*, decl_id>;
    stdx::option<made_by> wanted;
    if (const auto n{like.and_then([&](types::type& t) { return c_.nominal_of(t); })}) {
        if (!n->creator) { return bound_method::NONE; }
        wanted.emplace(n->creator->owner.get(), n->creator->decl);
    }

    for (const auto& group : TRY(bound_entries(user, impl_subject(c_, owner), name))) {
        auto found{bound_method::NONE};
        for (const auto entry : group) {
            const auto& m{*entry->owner->uir};
            const auto  pattern{yielded_inst(m, shape_of(m, entry->inst).interface)};
            const auto  ctor{pattern ? TRY(called_ctor(*entry, *pattern)) : stdx::none};
            if (!ctor) { continue; }
            const made_by from{ctor->owner.get(), ctor->decl};
            if (!wanted) { wanted.emplace(from); }
            if (*wanted == from) {
                found = bound_method::ONE_CONSTRUCTOR;
            } else if (!like) {
                return bound_method::UNRELATED;
            }
        }
        if (found != bound_method::NONE) { return found; }
    }
    return bound_method::NONE;
}

auto comp::impls::interface_bound_functions(const unit&      user,
                                            types::type&     owner,
                                            std::string_view name)
    -> result<std::vector<std::pair<gsl::not_null<const unit*>, inst_id>>> {
    std::vector<std::pair<gsl::not_null<const unit*>, inst_id>> found;
    for (const auto& group : TRY(bound_entries(user, impl_subject(c_, owner), name))) {
        for (const auto entry : group) {
            const auto& m{*entry->owner->uir};
            const auto  func{declared_func(m, m.decl_at(*written_in(*entry, name)))};
            if (func) { found.emplace_back(entry->owner, *func); }
        }
    }
    return found;
}

auto comp::impls::params_known(const impl_entry&                        entry,
                               decl_id                                  decl,
                               gsl::span<const stdx::option<ip::index>> bound,
                               bool on_value) -> std::vector<stdx::option<types::type&>> {
    const auto&   m{*entry.owner->uir};
    const auto    func{*declared_func(m, m.decl_at(decl))};
    const auto    shape{shape_of(m, entry.inst)};
    record_reader rec{m, m.data_of(func).pl.extra};
    auto          params{params_of(m, rec.body_field())};
    if (on_value && shape_of_signature(m, func).has_self) { params.erase(params.begin()); }

    std::vector<stdx::option<types::type&>> known(params.size());
    comp::bounded_bodies                    bodies{c_};
    bodies.with_stand_ins([&] {
        // An open parameter stands for any type, and what mentions one isn't known
        std::vector<ip::index> captures;
        for (const auto inst : method_captures_of(m, m.decl_at(decl))) {
            const auto at{inst ? std::ranges::find(shape.params, *inst) : shape.params.end()};
            const auto slot{static_cast<usize>(at - shape.params.begin())};
            captures.emplace_back(
                at != shape.params.end() && bound[slot]
                    ? *bound[slot]
                    : bodies.make_stand_in(*entry.owner, "_", "impl").get_ip_index());
        }
        analyzer sig{c_, *entry.owner};
        sig.enter(member_context{.captures = std::move(captures)});
        for (usize i{0}; i < params.size(); ++i) {
            record_reader p{m, m.data_of(params[i]).pl.extra};
            p.skip_str();
            const auto type_body{p.body_field()};
            if (type_body.empty() || is_auto_pattern(m, type_body)) { continue; }
            const auto type{sig.signature_type(type_body, m.src_of(params[i]))};
            if (type && !(*type)->is_poison() && !bodies.stand_in_within(**type)) {
                known[i].emplace(**type);
            }
        }
    });
    return known;
}

auto comp::impls::interfaces_by_arguments(const unit&                                 user,
                                          types::type&                                owner,
                                          std::string_view                            name,
                                          gsl::span<const stdx::option<types::type&>> given,
                                          bool on_value) -> result<solved_interfaces> {
    auto&             subject{impl_subject(c_, owner)};
    solved_interfaces out;
    const bool        all_typed{
        std::ranges::all_of(given, [](const auto& type) { return type.has_value(); })};
    for (const auto& group : TRY(bound_entries(user, subject, name))) {
        for (const auto held : group) {
            const auto&      entry{*held};
            const auto       decl{written_in(entry, name)};
            const auto&      m{*entry.owner->uir};
            const auto       func{declared_func(m, m.decl_at(*decl))};
            const auto       shape{shape_of(m, entry.inst)};
            impl_unification unified{.bound    = {},
                                     .captured = method_captures_of(m, m.decl_at(*decl))};
            DISCARD(TRY(impl_params_for(entry, subject, stdx::none, &unified.bound)));
            if (!func || unified.bound.size() != shape.params.size()) { continue; }

            record_reader rec{m, m.data_of(*func).pl.extra};
            auto          params{params_of(m, rec.body_field())};
            if (on_value && shape_of_signature(m, *func).has_self) { params.erase(params.begin()); }
            bool fits{given.size() <= params.size()};
            for (usize i{0}; fits && i < given.size(); ++i) {
                if (!given[i]) { continue; }
                record_reader p{m, m.data_of(params[i]).pl.extra};
                p.skip_str();
                const auto pattern{yielded_inst(m, p.body_field())};
                if (!pattern) { continue; }
                // A read-only `&T` borrows the value it is given
                const bool borrows{
                    m.tag_of(*pattern) == tag::ref_type && !types::pointee_of(*given[i]) &&
                    (record_reader{m, m.data_of(*pattern).pl.extra}.skip_ref().u32_field() &
                     flags::MUT) == 0};
                auto& value{*c_.ctx_.pool.value_type(*given[i])};
                auto& type{borrows ? c_.ctx_.get_reference(types::mut::CONSTANT, value) : value};
                const auto param{param_named(m, shape.params, unified.captured, *pattern)};
                if (!param) {
                    fits = !is_impl_shape(m, *pattern) ||
                           TRY(unify_impl_shape(entry, shape.params, *pattern, type, unified));
                    continue;
                }
                auto& slot{unified.bound[*param]};
                if (!slot) { slot.emplace(type.get_ip_index()); }
            }
            if (!fits) { continue; }
            if (std::ranges::any_of(unified.bound, [](const auto& v) { return !v; })) {
                // A literal with no type yet may be what would have solved it
                if (all_typed) {
                    out.waiting.emplace_back(params_known(entry, *decl, unified.bound, on_value));
                }
                continue;
            }

            std::vector<ip::index> values;
            for (const auto& value : unified.bound) { values.emplace_back(*value); }
            const auto iface{TRY(impl_interface(entry, values))};
            if (!iface || !TRY(impl_for(subject, *iface)) ||
                std::ranges::contains(out.interfaces, gsl::not_null{iface.raw()})) {
                continue;
            }
            out.interfaces.emplace_back(iface.raw());
        }
        // An impl of the prelude's is met by every type, so it counts only where no other does
        if (!out.interfaces.empty() || !out.waiting.empty()) { break; }
    }
    return out;
}

auto comp::impls::impls_by_result(const unit&                                      user,
                                  types::type&                                     owner,
                                  std::string_view                                 name,
                                  types::type&                                     wanted,
                                  const std::function<result<bool>(types::type&)>& gives,
                                  const source&                                    use)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    std::vector<gsl::not_null<impl_instance*>> found;
    for (const auto& group : TRY(bound_entries(user, impl_subject(c_, owner), name))) {
        for (const auto entry : group) {
            const auto& m{*entry->owner->uir};
            const auto  shape{shape_of(m, entry->inst)};

            std::vector<stdx::option<ip::index>> partial;
            DISCARD(TRY(impl_params_for(*entry, owner, stdx::none, &partial)));
            if (partial.size() != shape.params.size()) { continue; }

            // The open parameters come from the shape the result is written with
            std::vector<std::vector<ip::index>> solved;
            const auto                          decl{*written_in(*entry, name)};
            if (const auto func{declared_func(m, m.decl_at(decl))}) {
                impl_unification unified{.bound    = partial,
                                         .captured = method_captures_of(m, m.decl_at(decl))};
                record_reader    rec{m, m.data_of(*func).pl.extra};
                rec.skip_body();
                const auto returned{yielded_inst(m, rec.body_field())};
                if (returned && is_impl_shape(m, *returned) &&
                    TRY(unify_impl_shape(*entry, shape.params, *returned, wanted, unified)) &&
                    std::ranges::all_of(unified.bound,
                                        [](const auto& v) { return v.has_value(); })) {
                    auto& values{solved.emplace_back()};
                    for (const auto& value : unified.bound) { values.emplace_back(*value); }
                }
            }
            // Else one `type` left open is the result itself, or what it unwraps to
            if (std::ranges::count_if(partial, [](const auto& v) { return !v; }) == 1) {
                bool                   typed{true};
                std::vector<ip::index> values;
                for (usize k{0}; k < partial.size(); ++k) {
                    if (partial[k]) {
                        values.emplace_back(*partial[k]);
                        continue;
                    }
                    record_reader p{m, m.data_of(shape.params[k]).pl.extra};
                    p.skip_str();
                    typed = written_type(m, p.body_field()) == well_known::type_type;
                    values.emplace_back(wanted.get_ip_index());
                }
                if (typed) { solved.emplace_back(std::move(values)); }
            }

            for (const auto& params : solved) {
                const auto iface{impl_interface(*entry, params)};
                if (!iface || !*iface) { continue; }
                const auto applied{TRY(impl_for(owner, **iface))};
                if (!applied || applied->entry.get() != entry) { continue; }
                const auto member{TRY(impl_member(*applied, name, use))};
                const auto fn{member ? member->as_opt<function_ref>() : stdx::none};
                if (!fn || std::ranges::contains(found, gsl::not_null{applied.raw()})) { continue; }
                if (!TRY(gives(fn->fn->type->get_data().as<types::function>().return_type))) {
                    continue;
                }
                found.emplace_back(applied.raw());
            }
        }
        if (!found.empty()) { break; }
    }
    return found;
}

auto comp::impls::apply_impl(const impl_entry&                           entry,
                             types::type&                                target,
                             std::vector<gsl::not_null<impl_instance*>>& found,
                             stdx::option<types::type&>                  wanted) -> result<void> {
    const auto matched{TRY(match_impl(entry, target, wanted))};
    if (matched && TRY(impl_holds(*matched, wanted))) { found.emplace_back(matched.raw()); }
    return {};
}

auto comp::impls::match_impl(const impl_entry&          entry,
                             types::type&               target,
                             stdx::option<types::type&> wanted)
    -> result<stdx::option<impl_instance&>> {
    // The `Add(T)` of every other type would be made only to be ruled out
    if (entry.of_numbers && !types::is_numeric(target.get_kind()) &&
        target.get_kind() != types::type_kind::VECTOR) {
        return stdx::option<impl_instance&>{};
    }
    if (const auto names{c_.impl_names_.find(&entry)}; names != c_.impl_names_.end() &&
                                                       names->second.target &&
                                                       names->second.target.raw() != &target) {
        return stdx::option<impl_instance&>{};
    }
    const impl_key key{
        .entry = &entry, .target = &target, .interface = wanted ? &*wanted : nullptr};
    if (const auto known{c_.impl_matches_.find(key)}; known != c_.impl_matches_.end()) {
        return known->second;
    }

    // A plain impl of a declaration still resolving, as `impl P` while `P`'s initializer looks up
    // another type's members, can't name a type made before it. It's matched again once it resolves
    if (resolving_target(entry)) {
        ++c_.unresolved_impls_;
        return stdx::option<impl_instance&>{};
    }

    // Evaluating the impl's target may ask for this type's impls again, as `impl C.N` looking
    // inside `C`, which doesn't count the impl still being matched
    c_.impl_matches_.emplace(key, stdx::none);
    const auto matched{match_anew(entry, target, wanted)};
    if (!matched && c_.drops_errors()) { c_.impl_matches_.erase(key); }
    return matched;
}

auto comp::impls::match_anew(const impl_entry&          entry,
                             types::type&               target,
                             stdx::option<types::type&> wanted)
    -> result<stdx::option<impl_instance&>> {
    const impl_key key{
        .entry = &entry, .target = &target, .interface = wanted ? &*wanted : nullptr};
    c_.matching_targets_.emplace_back(&target);
    const auto matched{gsl::finally([&] { c_.matching_targets_.pop_back(); })};
    const auto params{TRY(impl_params_for(entry, target, wanted))};
    if (!params) { return stdx::option<impl_instance&>{}; }
    TRY(begin_applying(entry));
    const auto named{gsl::finally([&] { end_applying(); })};

    // A derive written for this target brings its requirements along, whatever its fields hold
    if (is_derived(entry) && !entry.derived_as) { c_.derived_matches_.insert(key); }

    auto& applied{*c_.arena_.make<impl_instance>(impl_instance{
        .entry     = &entry,
        .target    = &target,
        .params    = *params,
        .interface = TRY(impl_interface(entry, *params)),
        .prefix    = impl_symbol_prefix(entry, target),
    })};

    // Parameters taken from the interface asked for must build exactly that interface
    if (wanted && (!applied.interface || &*applied.interface != &*wanted)) {
        return stdx::option<impl_instance&>{};
    }
    if (wanted) {
        for (const auto value : applied.params) {
            applied.prefix += fmt::format(".{}", std::to_underlying(value));
        }
    }
    c_.impl_matches_.insert_or_assign(key, applied);
    return stdx::option<impl_instance&>{applied};
}

auto comp::impls::begin_applying(const impl_entry& entry) -> result<void> {
    // Once too deep, each impl on the way back gives up as well, where it would try the next
    c_.applying_overflowed_ |= c_.applying_depth_ >= MAX_APPLYING_DEPTH;
    if (c_.applying_overflowed_) {
        return c_.report(*entry.owner,
                         entry.owner->uir->src_of(entry.inst),
                         sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                         "Whether this impl applies to a type depends on the impls of another, "
                         "whose own depend on those of the next, without end");
    }
    ++c_.applying_depth_;
    return {};
}

auto comp::impls::end_applying() -> void {
    if (--c_.applying_depth_ == 0) { c_.applying_overflowed_ = false; }
}

auto comp::impls::impl_holds(impl_instance& matched, stdx::option<types::type&> wanted)
    -> result<bool> {
    const auto&    entry{*matched.entry};
    auto&          target{*matched.target};
    const impl_key key{
        .entry = &entry, .target = &target, .interface = wanted ? &*wanted : nullptr};
    if (const auto known{c_.impl_instances_.find(key)}; known != c_.impl_instances_.end()) {
        return known->second.has_value();
    }

    // Its `where` clause may ask for this type's impls again, which don't count it until it holds
    c_.impl_instances_.emplace(key, stdx::none);
    const auto holds{decide_holds(matched)};
    if (!holds) {
        // An error that is dropped leaves nothing decided, so the next to ask asks anew
        if (c_.drops_errors()) { c_.impl_instances_.erase(key); }
        return holds;
    }
    if (!*holds) { return false; }
    c_.impl_instances_.insert_or_assign(key, matched);
    if (c_.opts_.index) { note_applied_impl(entry, target); }
    return true;
}

auto comp::impls::decide_holds(impl_instance& matched) -> result<bool> {
    const auto& entry{*matched.entry};
    auto&       target{*matched.target};

    // An instance the impl's `where` clause doesn't hold for isn't given the impl
    if (const auto wheres{impl_where(*entry.owner->uir, entry.inst)}; !wheres.empty()) {
        // A `(condition)` can't be known for a stand-in, which the impl is then not counted on for
        const bool conditional{std::ranges::any_of(
            wheres, [](const where_check& item) { return item.subject.empty(); })};
        if (conditional && c_.checking_bounds() &&
            comp::bounded_bodies{c_}.stand_in_within(target)) {
            return false;
        }

        TRY(begin_applying(entry));
        const auto asked{gsl::finally([&] { end_applying(); })};
        analyzer   a{c_, *entry.owner};
        enter_impl(matched, a);
        if (const auto failed{TRY(where{a}.failed_where_item(wheres))}) {
            // Which types an impl covers is no call's mistake
            if (failed->says) {
                return c_.report(
                    *entry.owner, failed->at, sema::error::COMPILE_ERROR_REACHED, *failed->says);
            }
            return false;
        }
    }

    // Nor is one that would say how a value becomes what it already does on its own
    if (!matched.params.empty() && matched.interface && !entry.negative &&
        !c_.is_prelude_source(*entry.owner)) {
        conversions made{c_};
        const auto  as{made.made_as(*matched.interface)};
        if (as && as->what == conversions::kind::FROM && TRY(made.coerces(*as->other, target))) {
            return false;
        }
    }

    // Nor is an instance whose fields can't take a derived impl's defaults
    if (is_derived(entry) && !TRY(derived_fields_hold(matched))) { return false; }
    if (!matched.params.empty() && !c_.checking_bounds()) {
        comp::bounded_bodies{c_}.note_bounded_impl(entry);
    }
    return true;
}

auto comp::impls::note_applied_impl(const impl_entry& entry, const types::type& target) -> void {
    // A negative impl implements nothing for a target to be listed under
    if (entry.negative || entry.derived_for) { return; }

    // A derive has no block of its own to list members from
    const auto node{entry.owner->uir->decl_at(entry.decl).node};
    if (!node || !node->is<ast::impl_stmt>()) { return; }
    auto&                    held{c_.ctx_.applied_impls[&target]};
    const sema::applied_impl site{.owner = entry.owner->source, .block = *node};
    if (!std::ranges::contains(held, site)) { held.emplace_back(site); }
}

auto comp::impls::derived_requirement(const impl_entry& entry, types::type& required)
    -> const impl_entry& {
    for (const auto& known : c_.derived_requirements_) {
        if (known.base == &entry && known.required == &required) { return *known.entry; }
    }
    auto& made{*c_.arena_.make<impl_entry>(impl_entry{
        .owner       = entry.owner,
        .decl        = entry.decl,
        .inst        = entry.inst,
        .derived_as  = required,
        .derived_for = entry.derived_for,
    })};
    c_.derived_requirements_.emplace_back<derived_requirement_entry>(
        {.base = &entry, .required = &required, .entry = &made});
    return made;
}

auto comp::impls::derived_fields_hold(impl_instance& applied) -> result<bool> {
    auto&       target{*applied.target};
    auto&       iface{*applied.interface};
    const auto& u{*applied.entry->owner};
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, applied.entry->inst)};
    const auto& at{shape.interface.empty() ? m.src_of(applied.entry->inst)
                                           : m.src_of(shape.interface.back())};

    // A plain type's own derive is reported where it's written, an instance's leaves the impl off
    const auto declared{c_.nominal_of(target)};
    const bool of_instance{!shape.params.empty() || (applied.entry->derived_for && declared &&
                                                     (declared->in_call || declared->enclosing ||
                                                      declared->enclosing_impl))};
    const bool reports{!of_instance && !applied.entry->derived_as};
    const auto fail{[&](std::string why) -> result<bool> {
        if (reports) {
            DISCARD(c_.report(u,
                              at,
                              sema::error::UNMET_BOUND,
                              fmt::format("`{}` can't derive `{}`: {}",
                                          c_.ctx_.type_display_name(target),
                                          c_.ctx_.type_display_name(iface),
                                          why)));
        }
        return false;
    }};

    // Every member must have a default, which is all a derived impl has
    if (const auto n{c_.nominal_of(iface)}) {
        for (const auto& method : comp::dyn{c_}.interface_methods(*n)) {
            record_reader fn{*n->owner->uir, n->owner->uir->data_of(method.func).pl.extra};
            fn.skip_body().skip_body().skip_body().skip_u32();
            if ((fn.u32_field() & flags::BODYLESS) == 0) { continue; }
            if (shape.params.empty() || !applied.entry->derived_as) {
                DISCARD(c_.report(u,
                                  at,
                                  sema::error::MISSING_IMPL_METHOD,
                                  fmt::format("`{}` can't be derived: method `{}` has no default",
                                              c_.ctx_.type_display_name(iface),
                                              method.name)));
            }
            return false;
        }
        for (const auto& item : associated_items(*n->owner->uir, n->inst, true)) {
            if (item.defaulted) { continue; }
            DISCARD(
                c_.report(u,
                          at,
                          sema::error::MISSING_IMPL_METHOD,
                          fmt::format("`{}` can't be derived: associated type `{}` has no default",
                                      c_.ctx_.type_display_name(iface),
                                      item.name)));
            return false;
        }
    }

    const auto kind{target.get_kind()};
    const bool computes{analysis::operators::is_operator(c_, iface)};
    if (computes && kind != types::type_kind::STRUCT) {
        return fail("an operator is derived field by field, which only a struct has");
    }
    if (kind == types::type_kind::ENUM) { return true; }
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION) {
        return fail("only a struct, union or enum can be derived for");
    }

    TRY(c_.require_fields(u, at, target));
    const auto st{target.get_data().as_opt<types::struct_t>()};
    const auto un{target.get_data().as_opt<types::union_t>()};
    const auto fields{st ? st->fields : un->fields};
    const auto names{st ? st->field_names : un->field_names};
    const auto markers{st ? st->field_markers : un->field_markers};
    const auto skip{TRY(skip_marker_for(iface, u, at))};
    const auto shared{TRY(shared_beside(iface))};
    for (usize i{0}; i < fields.size(); ++i) {
        // A `void` variant has nothing to compare, and a skipped field is left out
        if (!fields[i]) { continue; }
        // What two values of the type give has every field, whatever they are compared by
        const bool skipped{i < markers.size() && std::ranges::contains(markers[i], skip)};
        if (skipped && !computes) { continue; }
        if (shared && TRY(comp::conformance{c_}.implements(*fields[i], *shared))) { continue; }
        // Any other interface may be asked of the field as the derive writes it
        if (!computes && TRY(comp::conformance{c_}.implements(*fields[i], iface))) { continue; }
        auto& wanted{*TRY(wanted_of_field(iface, target, *fields[i]))};
        if (TRY(comp::conformance{c_}.implements(*fields[i], wanted))) {
            const auto given{computes ? TRY(output_of(*fields[i], wanted, at)) : stdx::none};
            if (!given || types::is_same_unqualified(*given, *fields[i])) { continue; }
            return fail(fmt::format("field `{}` is a '{}', whose `{}` gives a '{}' instead",
                                    i < names.size() ? names[i] : std::string_view{"?"},
                                    c_.ctx_.type_display_name(*fields[i]),
                                    c_.ctx_.type_display_name(wanted),
                                    c_.ctx_.type_display_name(*given)));
        }
        return fail(fmt::format("{} `{}` is a '{}', which doesn't implement {}",
                                st ? "field" : "variant",
                                i < names.size() ? names[i] : std::string_view{"?"},
                                c_.ctx_.type_display_name(*fields[i]),
                                &wanted == &iface
                                    ? std::string{"it"}
                                    : fmt::format("`{}`", c_.ctx_.type_display_name(wanted))));
    }
    return true;
}

auto comp::impls::output_of(types::type& target, types::type& iface, const source& at)
    -> result<stdx::option<types::type&>> {
    const auto  n{c_.nominal_of(iface)};
    const auto  applied{TRY(impl_for(target, iface))};
    const auto& names{iface.get_data().as<types::interface_t>().assoc_type_names};
    if (!n || !applied || !std::ranges::contains(names, "Output")) {
        return stdx::option<types::type&>{};
    }
    const auto given{TRY(comp::dyn{c_}.associated_value(*n, *applied, "Output", at))};
    if (!c_.constants().is_type(given)) { return stdx::option<types::type&>{}; }
    return stdx::option<types::type&>{c_.constants().type_at(given)};
}

auto comp::impls::skip_marker_for(types::type& iface, const unit& u, const source& at)
    -> result<gsl::not_null<types::type*>> {
    // A `Skip` declared beside the interface leaves fields out of it, `builtin.Skip` otherwise
    if (const auto beside{TRY(type_beside(iface, "Skip"))}) { return beside.raw(); }
    return TRY(c_.prelude_type("Skip", u, at));
}

auto comp::impls::shared_beside(const types::type& iface) -> result<stdx::option<types::type&>> {
    // `std.Clone` names the fields that need no impl by a `Shared` beside it, as a copy will do
    const auto n{c_.nominal_of(iface)};
    if (!n || !c_.is_library_unit(*n->owner)) { return stdx::option<types::type&>{}; }
    return type_beside(iface, "Shared");
}

auto comp::impls::type_beside(const types::type& iface, std::string_view name)
    -> result<stdx::option<types::type&>> {
    const auto n{c_.nominal_of(iface)};
    if (!n) { return stdx::option<types::type&>{}; }
    const auto& owner{*n->owner};
    for (const auto decl : owner.uir->root_namespace().decls) {
        const auto& d{owner.uir->decl_at(decl)};
        if (owner.uir->string(d.name) != name || !d.node) { continue; }
        const auto value{TRY(comp::decls{c_}.analyze_decl(owner, decl, *d.node))};
        const auto index{value.as_opt<ip::index>()};
        if (index && c_.constants().is_type(*index)) {
            return stdx::option<types::type&>{c_.constants().type_at(*index)};
        }
        break;
    }
    return stdx::option<types::type&>{};
}

auto comp::impls::derive_fix_for(types::type& target, types::type& iface)
    -> result<stdx::option<diagnostic_fix>> {
    const auto kind{target.get_kind()};
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION &&
        kind != types::type_kind::ENUM) {
        return stdx::option<diagnostic_fix>{};
    }
    const auto declared{c_.nominal_of(target)};
    const auto n{c_.nominal_of(iface)};
    if (!declared || !n || declared->synthesized) { return stdx::option<diagnostic_fix>{}; }
    // A derive would only contradict the impl that says the type never implements this
    if (TRY(comp::conformance{c_}.denial_of(target, iface))) {
        return stdx::option<diagnostic_fix>{};
    }

    // Only an interface whose every member has a default can be derived
    for (const auto& method : comp::dyn{c_}.interface_methods(*n)) {
        record_reader fn{*n->owner->uir, n->owner->uir->data_of(method.func).pl.extra};
        fn.skip_body().skip_body().skip_body().skip_u32();
        if ((fn.u32_field() & flags::BODYLESS) != 0) { return stdx::option<diagnostic_fix>{}; }
    }
    for (const auto& item : associated_items(*n->owner->uir, n->inst, true)) {
        if (!item.defaulted) { return stdx::option<diagnostic_fix>{}; }
    }

    // The interface as the type's module names it: bare in its own module, or through `std`
    const auto& owner{*declared->owner};
    const auto  std_mod{c_.ctx_.modules.find_loaded_library_module("std")};
    const auto  std_dir{std_mod ? std_mod->path.parent_path() : std::filesystem::path{}};
    const auto  in_std{[&](const std::filesystem::path& path) {
        if (std_dir.empty()) { return false; }
        const auto rel{path.lexically_relative(std_dir)};
        return !rel.empty() && *rel.begin() != "..";
    }};
    if (in_std(owner.source->path) || c_.is_prelude_source(owner)) {
        return stdx::option<diagnostic_fix>{};
    }

    std::string spelled;
    const auto& iface_path{n->owner->source->path};
    if (n->owner == declared->owner) {
        spelled = n->name;
    } else if (c_.is_prelude_source(*n->owner)) {
        const auto path{std_mod ? sema::std_path_of(n->name) : stdx::none};
        spelled = path ? std::string{*path} : fmt::format("builtin.{}", n->name);
    } else if (in_std(iface_path)) {
        // `std/<dir>/mod.gh` is `std.<dir>`, and `std/mod.gh` is `std` itself
        if (iface_path == std_mod->path) {
            spelled = fmt::format("std.{}", n->name);
        } else if (iface_path.filename() == path_utils::DIRECTORY_MODULE &&
                   iface_path.parent_path().parent_path() == std_dir) {
            spelled = fmt::format("std.{}.{}", path_utils::module_name(iface_path), n->name);
        } else {
            return stdx::option<diagnostic_fix>{};
        }
    } else {
        return stdx::option<diagnostic_fix>{};
    }

    // Each field the derive reads must implement the interface itself, as the derive asks
    const auto st{target.get_data().as_opt<types::struct_t>()};
    const auto un{target.get_data().as_opt<types::union_t>()};
    if (st || un) {
        const auto& at{owner.uir->src_of(declared->inst)};
        const auto  skip{TRY(skip_marker_for(iface, owner, at))};
        const auto  shared{TRY(shared_beside(iface))};
        const auto  fields{st ? st->fields : un->fields};
        const auto  markers{st ? st->field_markers : un->field_markers};
        for (usize i{0}; i < fields.size(); ++i) {
            if (!fields[i]) { continue; }
            if (i < markers.size() && std::ranges::contains(markers[i], skip)) { continue; }
            if (shared && TRY(comp::conformance{c_}.implements(*fields[i], *shared))) { continue; }
            if (!TRY(comp::conformance{c_}.implements(*fields[i], iface))) {
                return stdx::option<diagnostic_fix>{};
            }
        }
    }

    // The declaration whose value wrote the type
    const auto written{owner.uir->src_of(declared->inst).as_opt<ast::node_id>()};
    if (!written) { return stdx::option<diagnostic_fix>{}; }
    const auto& tree{owner.source->ast};
    for (const auto id : tree.nodes_of<ast::decl_stmt>()) {
        const auto& decl{tree.get_as<ast::decl_stmt>(id)};
        const auto  value{decl.value.transform([](ast::expr_handle v) { return ast::node_id{v}; })};
        if (value && value->get_kind() == written->get_kind() &&
            value->get_index() == written->get_index()) {
            return sema::derive_fix(*owner.source, id, spelled);
        }
    }
    return stdx::option<diagnostic_fix>{};
}

auto comp::impls::scan_impls(types::type& target) -> result<void> {
    if (!c_.scanned_impls_.insert(&target).second) { return {}; }

    // A derive reports what its fields can't take, and an impl a member it declares over the type's
    std::vector<std::string_view> own;
    if (const auto n{c_.nominal_of(target)}) {
        if (const auto ns{n->owner->uir->namespace_of(n->inst)}) {
            for (const auto decl : ns->decls) {
                own.emplace_back(n->owner->uir->string(n->owner->uir->decl_at(decl).name));
            }
        }
    }
    DISCARD(TRY(chosen_impls(target, [&](const impl_group& group) {
        return !group.derives.empty() || std::ranges::any_of(group.matched, [](const auto matched) {
            return is_derived(*matched->entry);
        }) || std::ranges::any_of(own, [&](const auto name) {
            return std::ranges::any_of(group.matched, [&](const auto matched) {
                return written_in(*matched->entry, name).has_value();
            });
        });
    })));
    return {};
}

auto comp::impls::impl_interface(const impl_entry&          entry,
                                 gsl::span<const ip::index> params,
                                 stdx::option<types::type&> target)
    -> result<stdx::option<types::type&>> {
    if (entry.derived_as) { return stdx::option<types::type&>{*entry.derived_as}; }
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (shape.interface.empty()) { return stdx::option<types::type&>{}; }
    const auto src{m.src_of(entry.inst)};
    const bool derived{is_derived(entry)};
    const auto known{c_.impl_names_.find(&entry)};
    if (known != c_.impl_names_.end() && known->second.interface) {
        return known->second.interface;
    }
    // Which interfaces a type has can't depend on one that naming it would find
    if (derived && !c_.reading_derives_.insert(&entry).second) {
        return c_.report(*entry.owner,
                         src,
                         sema::error::CYCLIC_DEPENDENCY,
                         "What a type derives can't be named by way of the type itself");
    }
    const auto done{gsl::finally([&] {
        if (derived) { c_.reading_derives_.erase(&entry); }
    })};
    analyzer   a{c_, *entry.owner};
    // A nested or local type's derive reads what the type captured
    if (entry.derived_for) { a.enter(*c_.nominal_of(*entry.derived_for)); }

    // An interface argument may name the impl's parameters, as in `impl(T: type) Eq(T) for Box(T)`
    for (usize k{0}; k < params.size() && k < shape.params.size(); ++k) {
        bind_impl_param(a, m, shape.params[k], params[k]);
    }
    // Only a derive that names a constructor makes its interface from what it is for
    auto& interface{*TRY(named_interface(
        a,
        entry,
        shape.interface,
        [&] -> result<gsl::not_null<types::type*>> {
            if (entry.derived_for) { return entry.derived_for.raw(); }
            if (target) { return target.raw(); }
            if (params.size() < shape.params.size()) { return stdx::err{stop::POISON}; }
            return a.eval_type(shape.target, src);
        },
        src))};
    if (interface.is_poison()) { return stdx::err{stop::POISON}; }
    if (interface.get_kind() != types::type_kind::INTERFACE) {
        return c_.report(*entry.owner,
                         m.src_of(entry.inst),
                         sema::error::TYPE_MISMATCH,
                         fmt::format("'impl X for T' needs X to be an interface, not '{}'",
                                     c_.ctx_.type_display_name(interface)));
    }

    if (!derived && names_only(m, shape.interface)) {
        c_.impl_names_[&entry].interface.emplace(interface);
    }
    return stdx::option<types::type&>{interface};
}

auto comp::impls::interface_dispatcher(nominal& iface, std::string_view name) -> generic_fn& {
    for (const auto g : c_.generics_) {
        if (g->dispatch && &*g->dispatch == iface.type.get() && g->dispatch_name == name) {
            return *g;
        }
    }

    const auto& m{*iface.owner->uir};
    const auto  methods{comp::dyn{c_}.interface_methods(iface)};
    const auto  method{std::ranges::find(methods, name, &interface_method::name)};
    ASSERT(method != methods.end(), "a dispatcher is made for one of the interface's methods");
    // It's reported under the interface's declaration, as its methods aren't declarations
    const auto decl{iface.declaring_decl.value_or(m.root_namespace().decls.front())};

    auto& fn{*c_.generics_.emplace_back(c_.arena_.make<generic_fn>(generic_fn{
        .owner = iface.owner,
        .decl  = decl,
        .func  = method->func,
        .name  = fmt::format("{}.{}", c_.ctx_.type_display_name(*iface.type), name),
    }))};
    fn.dispatch.emplace(*iface.type);
    fn.dispatch_name = method->name;
    return fn;
}

auto comp::impls::impl_symbol_prefix(const impl_entry& entry, types::type& target) -> std::string {
    // A parameterized impl's methods are named for the instance they serve
    const auto n{c_.nominal_of(target)};
    const auto shape{shape_of(*entry.owner->uir, entry.inst)};

    // A derived impl's methods never take a bare name, which a type's own function may want
    if (is_derived(entry)) {
        // Those a derive brings along share its instruction, and may share a name too
        const auto required{
            entry.derived_as ? fmt::format(".req{}", compilation::nominal_number(*entry.derived_as))
                             : std::string{}};
        return fmt::format("derived{}.{}{}#{}",
                           entry.owner->index,
                           std::to_underlying(entry.inst),
                           required,
                           n ? n->symbol_prefix : std::string{});
    }

    // Qualify since two modules may implement the same interface at the same instruction
    if (!n) {
        return fmt::format("{}{}.{}#{}",
                           shape.params.empty() ? "impl" : "pimpl",
                           entry.owner->index,
                           std::to_underlying(entry.inst),
                           structural_symbol(target));
    }
    if (shape.params.empty()) { return {}; }
    // A module-level type has no prefix of its own, so its spelling tells two of them apart
    const auto served{n->symbol_prefix.empty() ? comp::generics{c_}.mangle_type(target)
                                               : n->symbol_prefix};
    return fmt::format("pimpl{}#{}", std::to_underlying(entry.inst), served);
}

auto comp::impls::structural_symbol(const types::type& t) -> std::string {
    // A module-level type has no prefix of its own
    if (const auto n{c_.nominal_of(t)}) {
        return n->symbol_prefix.empty() ? comp::generics{c_}.mangle_type(t) : n->symbol_prefix;
    }
    // `mut?` is also constant, so it's spelled apart from a plain view of its own
    const auto  mut{t.is_poly()       ? "q"
                    : t.is_volatile() ? (t.is_constant() ? "v" : "mv")
                    : t.is_constant() ? ""
                                      : "m"};
    const auto& data{t.get_data()};
    if (const auto s{data.as_opt<types::slice>()}) {
        return fmt::format(
            "S{}{}.{}", mut, s->null_terminated ? "z" : "", structural_symbol(s->underlying));
    }
    if (const auto a{data.as_opt<types::array>()}) {
        return fmt::format("A{}{}{}.{}",
                           a->len.symbol(),
                           mut,
                           a->null_terminated ? "z" : "",
                           structural_symbol(a->underlying));
    }
    if (const auto p{data.as_opt<types::pointer>()}) {
        return fmt::format(
            "P{}{}.{}", p->to_fn_slot ? "s" : "", mut, structural_symbol(p->underlying));
    }
    if (const auto r{data.as_opt<types::reference>()}) {
        return fmt::format("R{}.{}", mut, structural_symbol(r->underlying));
    }
    if (const auto tuple{types::tuple_of(t)}) {
        std::string spelled{fmt::format("T{}{}", tuple->fields.size(), tuple->is_c_abi ? "x" : "")};
        for (const auto element : tuple->fields) {
            spelled += fmt::format(".{}", structural_symbol(*element));
        }
        return spelled;
    }
    if (const auto anon{types::anonymous_struct_of(t)}) {
        std::string spelled{fmt::format("N{}", anon->fields.size())};
        for (usize i{0}; i < anon->fields.size(); ++i) {
            spelled +=
                fmt::format(".{}.{}", anon->field_names[i], structural_symbol(anon->type_at(i)));
        }
        return spelled;
    }
    return c_.ctx_.type_display_name(t);
}

auto comp::impls::enter_impl(impl_instance& applied, analyzer& a) -> void {
    const auto shape{shape_of(*applied.entry->owner->uir, applied.entry->inst)};
    a.enter(impl_context(applied));
    for (usize i{0}; i < shape.params.size(); ++i) {
        bind_impl_param(a, *applied.entry->owner->uir, shape.params[i], applied.params[i]);
    }
}

auto comp::impls::impl_context(impl_instance& applied) -> member_context {
    return member_context{
        .captures      = {},
        .self_type     = *applied.target,
        .symbol_prefix = applied.prefix,
        .scope         = c_.nominal_of(*applied.target),
        .impl          = applied,
        .on_use        = !applied.params.empty(),
    };
}

auto comp::impls::impl_member(impl_instance& applied, std::string_view name, const source& use)
    -> result<stdx::option<operand>> {
    const auto& u{*applied.entry->owner};
    const auto& m{*u.uir};
    const auto  ns{block_of(*applied.entry)};
    if (ns) {
        for (const auto decl : ns->decls) {
            if (m.string(m.decl_at(decl).name) != name) { continue; }
            return stdx::option<operand>{
                TRY(comp::decls{c_}.analyze_impl_decl(applied, decl, use))};
        }
    }

    // A function the target declares itself meets the method, ahead of the interface's default
    if (const auto own{comp::conformance{c_}.body_method_for(applied, name)}) {
        const auto& d{own->owner->owner->uir->decl_at(own->decl)};
        return stdx::option<operand>{
            TRY(comp::decls{c_}.analyze_member(*own->owner, own->decl, source{*d.node}))};
    }
    if (auto method{TRY(default_method(applied, name))}) { return method; }
    return default_associated(applied, name);
}

auto comp::impls::default_associated(impl_instance& applied, std::string_view name)
    -> result<stdx::option<operand>> {
    if (!applied.interface) { return stdx::option<operand>{}; }
    const auto iface{c_.nominal_of(*applied.interface)};
    if (!iface) { return stdx::option<operand>{}; }

    // An associated type or constant the impl leaves out takes the interface's default
    const auto&   m{*iface->owner->uir};
    record_reader rec{m, m.data_of(iface->inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto item{rec.str_field()};
            rec.skip_body();
            const auto fallback{rec.body_field()};
            if (item != name || fallback.empty()) { continue; }
            return stdx::option<operand>{
                TRY(comp::dyn{c_}.associated_default(*iface, *applied.target, name))};
        }
    }

    return stdx::option<operand>{};
}

auto comp::impls::default_method(impl_instance& applied, std::string_view name)
    -> result<stdx::option<operand>> {
    if (!applied.interface) { return stdx::option<operand>{}; }
    const auto iface{c_.nominal_of(*applied.interface)};
    if (!iface) { return stdx::option<operand>{}; }

    const auto&   u{*iface->owner};
    const auto&   m{*u.uir};
    record_reader rec{m, m.data_of(iface->inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            rec.skip_str().skip_body().skip_body();
        }
    }

    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto method{rec.str_field()};
        rec.skip_u32();
        const auto signature{rec.body_field()};
        rec.skip_body();
        if (method != name) { continue; }
        if (const auto known{applied.defaults.find(i)}; known != applied.defaults.end()) {
            return stdx::option<operand>{known->second};
        }
        if (const auto known{c_.sealed_defaults_.find({&applied, i})};
            known != c_.sealed_defaults_.end()) {
            return stdx::option<operand>{known->second};
        }

        // A method reading the interface's associated items closes over them
        auto func{yielded_inst(m, signature)};
        if (!func) { return stdx::option<operand>{}; }
        member_context read;
        if (m.tag_of(*func) == tag::closure) {
            read = TRY(
                comp::dyn{c_}.method_captures(*iface, *func, applied, stdx::none, m.src_of(*func)));
            record_reader closure{m, m.data_of(*func).pl.extra};
            func = as_inst(*closure.ref_field());
        }

        if (!func || m.tag_of(*func) != tag::func) { return stdx::option<operand>{}; }

        record_reader fn{m, m.data_of(*func).pl.extra};
        fn.skip_body().skip_body().skip_body().skip_u32();
        if ((fn.u32_field() & flags::BODYLESS) != 0) { return stdx::option<operand>{}; }

        // Its body's types count how long a chain of types made by one another they end
        const auto  on{c_.nominal_of(*applied.target)};
        const usize depth{on ? on->made_depth + 1 : 0};

        // A plain impl's default is named in the impl's scope, like the methods it writes out
        auto member{impl_context(applied)};
        member.captures      = std::move(read.captures);
        member.pack_captures = std::move(read.pack_captures);
        const auto&       impl_unit{*applied.entry->owner};
        const std::string symbol{
            applied.prefix.empty()
                ? TRY(comp::decls{c_}.scoped_symbol(impl_unit, applied.entry->inst, method))
                : fmt::format("{}.{}", applied.prefix, method)};
        member.symbol = symbol;
        // A default counts on its interface, whatever bounds the impl has
        member.bounds = c_.bounds_within(
            iface->bounds, {held_bound{.subject = applied.target, .iface = iface->type}});
        // An interface local to a function has no declaration to report it under
        const auto owner_decl{iface->declaring_decl.value_or(m.root_namespace().decls.front())};
        const auto value{TRY(c_.declare_function(u, owner_decl, *func, member))};
        // Messages name the method, not the declaration it is reported under
        if (const auto made{value.as_opt<function_ref>()}) {
            if (made->fn->source_name.empty()) { made->fn->source_name = method; }
            if (!made->fn->sealed) { made->fn->made_depth = depth; }
        }
        if (applied.sealed) {
            c_.sealed_defaults_.emplace(std::pair{&applied, i}, value);
        } else {
            applied.defaults.emplace(i, value);
        }
        return stdx::option<operand>{value};
    }

    return stdx::option<operand>{};
}

auto impls::analyze_interface_decl(inst_id inst) -> result<operand> {
    // First, since a capture known only at runtime is what stops a `const` one being compile time
    const auto declared{TRY(a_.analyze_nominal_decl(inst, types::type_kind::INTERFACE))};
    auto&      n{*a_.comp_.nominal_of(a_.comp_.constants().type_at(declared.as<ip::index>()))};

    // Only a `dyn`'s name reads the payload, so it lists only the associated items' names
    if (n.state == nominal_state::DECLARED) {
        auto&         ctx{a_.comp_.ctx()};
        record_reader rec{a_.record(inst)};
        for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
        rec.skip_body();
        std::array<gsl::span<std::string_view>, 2> names;
        for (auto& list : names) {
            const auto count{rec.count()};
            list = make_uninit_span<std::string_view>(ctx.arena, count);
            for (u32 i{0}; i < count; ++i) {
                list[i] = a_.comp_.lasting_name(rec.str_field());
                rec.skip_body().skip_body();
            }
        }

        n.type->resolve<types::type::data_t>(types::interface_t{
            .method_sigs        = {},
            .method_src_indices = {},
            .method_names       = {},
            .method_is_pub      = {},
            .requirement_count  = 0,
            .assoc_type_names   = names[0],
            .assoc_const_names  = names[1],
            .ast_methods        = {},
            .ast_assoc_types    = {},
            .ast_assoc_consts   = {},
            .enclosing          = *a_.u_.source,
        });
    }

    n.state = nominal_state::RESOLVED;
    if (!n.declaring_decl) { n.declaring_decl = a_.declaring_; }
    if (!a_.is_comptime()) {
        return a_.comp_.report(a_.u_,
                               a_.src_of(inst),
                               sema::error::TYPE_USED_AS_VALUE,
                               "An interface is a type, so it is declared with `const`");
    }
    return a_.interned_type(*n.type);
}

} // namespace ghoti::sema::analysis
