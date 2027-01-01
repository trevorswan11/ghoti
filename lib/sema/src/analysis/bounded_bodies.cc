#include "bounded_bodies.hh"

#include <algorithm>
#include <functional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "conformance.hh"
#include "decls.hh"
#include "dyn.hh"
#include "generics.hh"
#include "gir/module.hh"
#include "impls.hh"
#include "index.hh"
#include "markers.hh"
#include "members.hh"
#include "module/sema/error.hh"
#include "operators.hh"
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
#include "types/conversions.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// Marks a stand-in's type key apart from every nominal's
constexpr u64 STAND_IN_MARKER{0x73746e645f696e5f};

// The stand-in a value's type is, or points or refers to
[[nodiscard]] auto stand_in_behind(types::type& t) -> stdx::option<types::type&> {
    if (t.get_kind() == types::type_kind::STAND_IN) { return t; }
    const auto pointee{types::pointee_of(t)};
    if (pointee && pointee->get_kind() == types::type_kind::STAND_IN) { return *pointee; }
    return stdx::none;
}

// How a binary operator reads in a message
[[nodiscard]] auto spelled(tag t) -> std::string_view {
    switch (t) {
    case tag::cmp_eq: return "==";
    case tag::cmp_ne: return "!=";
    case tag::cmp_lt: return "<";
    case tag::cmp_le: return "<=";
    case tag::cmp_gt: return ">";
    case tag::cmp_ge: return ">=";
    default:          return "this operator";
    }
}

} // namespace

auto comp::bounded_bodies::make_stand_in(const unit&      owner,
                                         std::string_view name,
                                         std::string_view generic) -> types::type& {
    const types::key_t key{types::type_kind::STAND_IN,
                           types::mut::CONSTANT,
                           STAND_IN_MARKER,
                           c_.ctx_.declared_types++};
    auto&              type{*c_.ctx_.pool[key]};
    const auto         id{static_cast<u32>(c_.stand_ins_.size())};
    type.resolve<types::stand_in>(c_.lasting_name(name), id);
    auto& info{*c_.stand_ins_.emplace_back(
        c_.arena_.make<stand_in_info>(&owner, c_.lasting_name(generic)))};
    info.type = stdx::option<const types::type&>{type};
    settle_copy(info);
    return type;
}

auto comp::bounded_bodies::settle_copy(const stand_in_info& info) -> void {
    if (!info.type) { return; }
    const bool copied{info.dependent || std::ranges::any_of(info.bounds, [&](const auto bound) {
                          return comp::markers{c_}.is_copy(*bound);
                      })};
    auto&      marked{c_.ctx_.move_only_types};
    if (copied) {
        marked.erase(info.type.raw());
    } else {
        marked.insert(info.type.raw());
    }
}

auto comp::bounded_bodies::set_dependent(stand_in_info& info, bool dependent) -> void {
    info.dependent = dependent;
    settle_copy(info);
}

auto comp::bounded_bodies::stand_in_of(const types::type& t) -> stdx::option<stand_in_info&> {
    const auto s{t.get_data().as_opt<types::stand_in>()};
    if (!s || s->id >= c_.stand_ins_.size()) { return stdx::none; }
    return *c_.stand_ins_[s->id];
}

auto comp::bounded_bodies::unknown_value(std::string_view name, types::type& type) -> ip::index {
    return c_.constants().intern(
        ip::undefined_value{.name = c_.lasting_name(name), .id = ++c_.ctx_.declared_types}, type);
}

auto comp::bounded_bodies::stand_in_within(types::type& t, u32 depth)
    -> stdx::option<types::type&> {
    constexpr u32 DEPTH_LIMIT{8};
    if (depth > DEPTH_LIMIT) { return stdx::none; }
    if (t.get_kind() == types::type_kind::STAND_IN) { return t; }
    const auto& data{t.get_data()};
    if (const auto pointee{types::pointee_of(t)}) { return stand_in_within(*pointee, depth + 1); }
    if (const auto s{data.as_opt<types::slice>()}) {
        return stand_in_within(s->underlying, depth + 1);
    }
    if (const auto a{data.as_opt<types::array>()}) {
        return stand_in_within(a->underlying, depth + 1);
    }

    // A type constructor's instance made from a stand-in, like `Option(T)`
    const auto n{c_.nominal_of(t)};
    if (!n || !n->creator) { return stdx::none; }
    for (const auto& b : n->creator->bindings) {
        if (!b.value || !c_.constants().is_type(*b.value)) { continue; }
        auto& bound{c_.constants().type_at(*b.value)};
        if (const auto found{stand_in_within(bound, depth + 1)}) { return found; }
    }
    return stdx::none;
}

auto comp::bounded_bodies::add_bound(stand_in_info& info, types::type& iface, const source& at)
    -> void {
    c_.bound_log_.emplace_back<bound_undo>({.info         = &info,
                                            .bounds       = info.bounds.size(),
                                            .written      = info.written.size(),
                                            .had_bound_at = info.bound_at.has_value()});
    // `@This()` in what the bound requires is the stand-in itself
    const auto subject{info.type.transform([&](const types::type& t) -> types::type& {
        return c_.constants().type_at(t.get_ip_index());
    })};
    add_required(info, subject, iface);
    info.written.emplace_back(&iface);
    if (!info.bound_at) { info.bound_at.emplace(at); }
    settle_copy(info);
}

auto comp::bounded_bodies::undo_bounds(usize mark) -> void {
    while (c_.bound_log_.size() > mark) {
        const auto& undo{c_.bound_log_.back()};
        auto&       info{*undo.info};
        info.bounds.erase(info.bounds.begin() + static_cast<isize>(undo.bounds), info.bounds.end());
        info.written.erase(info.written.begin() + static_cast<isize>(undo.written),
                           info.written.end());
        if (!undo.had_bound_at) { info.bound_at.reset(); }
        settle_copy(info);
        c_.bound_log_.pop_back();
    }
}

auto comp::bounded_bodies::add_required(stand_in_info&             info,
                                        stdx::option<types::type&> subject,
                                        types::type&               iface) -> void {
    std::vector<gsl::not_null<types::type*>> pending{&iface};
    while (!pending.empty()) {
        const auto next{pending.back()};
        pending.pop_back();
        if (std::ranges::contains(info.bounds, next)) { continue; }
        info.bounds.emplace_back(next);

        // `I(Name = T)` is kept whole, so the same bound elsewhere matches, and brings `I`
        if (const auto bound{next->get_data().as_opt<types::bound_t>()}) {
            pending.emplace_back(&bound->interface);
            continue;
        }
        if (const auto n{c_.nominal_of(*next)}) {
            comp::conformance rules{c_};
            if (!subject) {
                for (const auto& required : rules.interface_requirements(*n)) {
                    pending.emplace_back(required.type);
                }
                continue;
            }
            for (const auto& required : rules.requirements_for(*n, *subject)) {
                pending.emplace_back(required.type);
            }
        }
    }
}

auto comp::bounded_bodies::note_bounded_generic(generic_fn& g) -> void {
    if (c_.bounded_seen_.insert(&g).second) { c_.bounded_pending_.emplace_back(&g); }
}

auto comp::bounded_bodies::note_bounded_impl(const impl_entry& entry) -> void {
    if (c_.bounded_impls_seen_.insert(&entry).second) { c_.bounded_impls_.emplace_back(&entry); }
}

auto comp::bounded_bodies::check_bounded_generics() -> void {
    // In the order they were met, so reports read top to bottom
    for (usize i{0}; i < c_.bounded_pending_.size() && !c_.cancelled(); ++i) {
        check_bounded_body(*c_.bounded_pending_[i]);
    }
    c_.bounded_pending_.clear();
    for (usize i{0}; i < c_.bounded_impls_.size() && !c_.cancelled(); ++i) {
        comp::impls{c_}.check_bounded_impl(*c_.bounded_impls_[i]);
    }
    c_.bounded_impls_.clear();
}

auto comp::bounded_bodies::add_stand_in_fact(types::type& subject, types::type& iface) -> void {
    stand_in_info implied{.owner = &c_.root_unit(), .generic = {}};
    add_required(implied, subject, iface);
    for (const auto bound : implied.bounds) {
        c_.stand_in_facts_.emplace_back<stand_in_fact>({.subject = &subject, .iface = bound});
    }
}

auto comp::bounded_bodies::facts_of(const types::type& subject) const
    -> std::vector<gsl::not_null<types::type*>> {
    std::vector<gsl::not_null<types::type*>> found;
    for (const auto& fact : c_.stand_in_facts_) {
        if (types::is_same_unqualified(*fact.subject, subject)) { found.emplace_back(fact.iface); }
    }
    return found;
}

auto comp::bounded_bodies::in_check() noexcept -> literals& { return c_.bodies_in_check_; }

auto comp::bounded_bodies::check_bounded_body(generic_fn& g) -> void {
    // A parameterized impl's or type's own check covers its methods
    const bool made{g.impl    ? !g.impl->params.empty()
                    : g.scope ? g.scope->in_call || !g.scope->symbol_prefix.empty()
                              : false};
    if (g.env || made) { return; }
    run_bounded_check([&] {
        analyzer checker{c_, *g.owner};
        DISCARD(analysis::bounded_bodies{checker}.check_bounded_body(g, false));
    });
}

auto comp::bounded_bodies::dependent_type(std::string_view name) -> operand {
    const auto& type{make_stand_in(c_.root_unit(), name, {})};
    set_dependent(*stand_in_of(type), true);
    return operand{type.get_ip_index()};
}

auto comp::bounded_bodies::unknown_of(types::type& type) -> ip::index {
    if (type.get_kind() == types::type_kind::TYPE) { return dependent_type("_").as<ip::index>(); }
    return c_.constants().intern(ip::undefined_value{}, type);
}

auto comp::bounded_bodies::note_if_generic(const operand& method) -> void {
    if (const auto g{method.as_opt<generic_ref>()}) { note_bounded_generic(*g->fn); }
}

auto comp::bounded_bodies::check_members(types::type& type, bool judged) -> void {
    const auto n{c_.nominal_of(type)};
    if (!n || type.get_kind() == types::type_kind::INTERFACE) { return; }
    const auto& u{*n->owner};
    const auto  ns{u.uir->namespace_of(n->inst)};
    if (!ns) { return; }
    for (const auto member : ns->decls) {
        const auto& d{u.uir->decl_at(member)};
        if (d.kind != decl_kind::VALUE || !d.node || c_.is_deferred_error(u, d)) { continue; }
        const auto value{comp::decls{c_}.analyze_member(*n, member, *d.node)};
        if (!value) { continue; }
        check_method(*value, judged);
        if (const auto nested{comp::decls{c_}.declared_type(u, d.value_body, *value)}) {
            check_members(*nested, judged);
        }
    }
}

auto comp::bounded_bodies::check_method(const operand& method, bool judged) -> void {
    if (const auto fn{method.as_opt<function_ref>()}) {
        if (judged) { analyze_scratch(*fn->fn); }
        return;
    }
    const auto generic{method.as_opt<generic_ref>()};
    if (!generic) { return; }

    // A method's own `where` bounds its type's parameters for that method alone
    const usize bounds{c_.bound_log_.size()};
    const usize facts{c_.stand_in_facts_.size()};
    auto&       g{*generic->fn};
    analyzer    checker{c_, *g.owner};
    DISCARD(analysis::bounded_bodies{checker}.check_bounded_body(g, judged));
    undo_bounds(bounds);
    c_.stand_in_facts_.erase(c_.stand_in_facts_.begin() + static_cast<isize>(facts),
                             c_.stand_in_facts_.end());
}

auto comp::bounded_bodies::analyze_scratch(instance& fn) -> void {
    // A method these types don't have holds nothing to judge
    if (fn.analyzed || fn.unmet) { return; }
    fn.queued   = true;
    fn.analyzed = true;
    gir::module_t scratch{*fn.owner->source, c_.arena_, c_.constants()};
    auto&         gir_fn{scratch.add_function(fn.symbol, *fn.type)};
    analyzer      body{c_, *fn.owner, fn, gir_fn};
    if (fn.generator) { body.generate(*fn.generator); }
    DISCARD(body.analyze_function());
}

auto comp::bounded_bodies::run_bounded_check(const std::function<void()>& check) -> void {
    c_.stand_in_facts_.clear();
    c_.bound_log_.clear();
    const usize warnings_before{c_.warnings_.size()};
    const auto  before{c_.speculate()};
    ++c_.checking_bounds_;
    check();
    --c_.checking_bounds_;

    // Only a use the bounds don't allow is the check's to report; a call reports the rest
    auto produced{c_.diagnostics_.split_off(before.diagnostics)};
    c_.abandon(before);
    DISCARD(c_.warnings_.split_off(warnings_before));
    for (auto& d : produced) {
        // An interface's default is checked for each impl taking it, and reported once
        if (d.get_error() == sema::error::BODY_EXCEEDS_BOUNDS &&
            !std::ranges::contains(c_.diagnostics_, d)) {
            c_.diagnostics_.emplace_back(std::move(d));
        }
    }
}

auto comp::bounded_bodies::with_stand_ins(const std::function<void()>& work) -> void {
    auto        facts{std::exchange(c_.stand_in_facts_, {})};
    auto        bounds{std::exchange(c_.bound_log_, {})};
    const usize warnings_before{c_.warnings_.size()};
    const auto  before{c_.speculate()};
    ++c_.checking_bounds_;
    work();
    --c_.checking_bounds_;
    c_.abandon(before);
    DISCARD(c_.warnings_.split_off(warnings_before));
    c_.stand_in_facts_ = std::move(facts);
    c_.bound_log_      = std::move(bounds);
}

auto comp::bounded_bodies::bound_by_clause(analyzer&                    sig,
                                           const module_t&              m,
                                           gsl::span<const where_check> clause) -> bool {
    for (const auto& item : clause) {
        if (item.subject.empty()) { continue; }
        const auto& at{m.src_of(item.bound.back())};
        const auto  subject{sig.eval_type(item.subject, at)};
        if (!subject) { return false; }
        const auto info{stand_in_of(**subject)};
        if (!info) { continue; }
        const auto iface{sig.eval_type(item.bound, at)};
        if (!iface || !is_bound_kind((*iface)->get_kind())) { return false; }
        add_bound(*info, **iface, at);
    }
    return true;
}

auto bounded_bodies::check_bounded_body(generic_fn& g, bool judged) -> result<void> {
    // One that a type it makes names, as `const Again = Wrap;` in `Wrap`, is being checked already
    auto&           in_check{comp::bounded_bodies{a_.comp_}.in_check()};
    const std::pair literal{g.owner, g.func};
    if (std::ranges::contains(in_check, literal)) { return {}; }
    in_check.emplace_back(literal);
    const auto done{gsl::finally([&] { in_check.pop_back(); })};

    const auto&   m{*g.owner->uir};
    const auto&   at_fn{m.src_of(g.func)};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    param_body{rec.body_field()};
    const auto    params{params_of(m, param_body)};
    const auto    ret{rec.body_field()};
    rec.skip_body().skip_u32().skip_u32().skip_body();
    const auto impl_bounds{impl_bounds_of(rec)};
    const auto generic{m.string(m.decl_at(g.decl).name)};

    // A bound counts the written parameters, which a method's `self` comes before
    usize self_params{0};

    // Each `comptime T: type` and `auto` parameter gets a stand-in; packs and patterns wait
    analyzer sig{a_.comp_, *g.owner};
    sig.enter(member_context{.captures      = g.captures,
                             .pack_captures = g.pack_captures,
                             .self_type     = g.self_type,
                             .scope         = g.scope,
                             .impl          = g.impl,
                             .bounds        = g.bounds});
    std::vector<call_arg>                    args;
    std::vector<gsl::not_null<types::type*>> stand_ins;
    std::vector<stdx::option<types::type&>>  param_stand_ins(params.size());
    for (usize i{0}; i < params.size(); ++i) {
        const auto    param{params[i]};
        record_reader p{m, m.data_of(param).pl.extra};
        const auto    name{p.str_field()};
        const auto    type_body{p.body_field()};
        p.skip_body();
        const auto param_flags{p.u32_field()};
        if ((param_flags & flags::PARAM_PACK) != 0) { return {}; }

        if ((param_flags & flags::PARAM_SELF) != 0) {
            const auto how{static_cast<ast::type_modifier::modifier>(p.u32_field())};
            const auto self{
                comp::members{a_.comp_}.self_param_type({.self_type = g.self_type}, how)};
            if (!self) { return {}; }
            const operand value{gir::value{gir::local_id{}, *self}};
            sig.bind(param, value);
            args.emplace_back(call_arg{.value = value});
            self_params = 1;
            continue;
        }

        if ((param_flags & flags::PARAM_COMPTIME) != 0) {
            const auto written{written_type(m, type_body)};
            if (written == well_known::type_type) {
                auto& stand_in{
                    comp::bounded_bodies{a_.comp_}.make_stand_in(*g.owner, name, generic)};
                sig.bind(param, operand{stand_in.get_ip_index()});
                args.emplace_back(call_arg{.value = operand{stand_in.get_ip_index()}});
                stand_ins.emplace_back(&stand_in);
                continue;
            }

            // A compile-time value is unknown to the check, so what reads it isn't judged
            if (type_body.empty() || written == well_known::auto_type) { return {}; }
            auto&      declared{*TRY(sig.signature_type(type_body, m.src_of(param)))};
            const auto unknown{comp::bounded_bodies{a_.comp_}.unknown_value(name, declared)};
            sig.bind(param, operand{unknown});
            args.emplace_back(call_arg{.value = operand{unknown}});
            continue;
        }

        // An `auto` parameter's type is a stand-in, which `where @TypeOf(x): I` or `impl I` bounds
        if (type_body.empty() || written_type(m, type_body) == well_known::auto_type) {
            auto&         stand_in{comp::bounded_bodies{a_.comp_}.make_stand_in(
                *g.owner, fmt::format("@TypeOf({})", name), generic)};
            const operand value{gir::value{gir::local_id{}, stand_in}};
            sig.bind(param, value);
            args.emplace_back(call_arg{.value = value});
            stand_ins.emplace_back(&stand_in);
            param_stand_ins[i] = stand_in;
            continue;
        }

        // `&auto` takes a reference to a stand-in, which its bounds are about
        if (is_auto_pattern(m, type_body)) {
            auto&      pattern{*TRY(sig.pattern_type(type_body, m.src_of(param)))};
            auto&      stand_in{comp::bounded_bodies{a_.comp_}.make_stand_in(
                *g.owner, fmt::format("Child(@TypeOf({}))", name), generic)};
            const auto type{comp::generics{a_.comp_}.pattern_over(pattern, stand_in)};
            if (!type) { return {}; }
            const operand value{gir::value{gir::local_id{}, *type}};
            sig.bind(param, value);
            args.emplace_back(call_arg{.value = value});
            stand_ins.emplace_back(&stand_in);
            param_stand_ins[i] = stand_in;
            continue;
        }
        args.emplace_back(call_arg{.value = a_.void_value()});
    }

    // A `where` bound on a stand-in comes first, since a later parameter's `impl` bound may need it
    const auto wheres{func_where(m, g.func)};
    if (!comp::bounded_bodies{a_.comp_}.bound_by_clause(sig, m, wheres)) { return {}; }

    // An `impl` bound reads earlier parameters and their bounds, so each is resolved in turn
    usize      prepared{0};
    const auto prepare_through{[&](stdx::option<inst_id> last) -> result<void> {
        while (prepared < param_body.size()) {
            const auto inst{param_body[prepared++]};
            if (m.tag_of(inst) != tag::param) { TRY(sig.prepare(inst)); }
            if (last && inst == *last) { break; }
        }
        return {};
    }};
    for (const auto& bound : impl_bounds) {
        const auto bounded{bound.param + self_params};
        if (bounded >= params.size() || !param_stand_ins[bounded]) { return {}; }
        auto&       info{*comp::bounded_bodies{a_.comp_}.stand_in_of(*param_stand_ins[bounded])};
        const auto& at{m.src_of(params[bounded])};
        for (const auto written : bound.interfaces) {
            TRY(prepare_through(as_inst(written)));
            auto& iface{*TRY(sig.resolve_type(written, at))};
            if (!is_bound_kind(iface.get_kind())) { return {}; }
            comp::bounded_bodies{a_.comp_}.add_bound(info, iface, at);
        }
    }
    TRY(prepare_through(stdx::none));

    // Facts about types built from stand-ins, as `[]T: I`
    for (const auto& item : wheres) {
        if (item.subject.empty()) { continue; }
        const auto&          at{m.src_of(item.bound.back())};
        auto&                subject{*TRY(sig.eval_type(item.subject, at))};
        comp::bounded_bodies known{a_.comp_};
        if (known.stand_in_of(subject)) { continue; }
        auto& iface{*TRY(sig.eval_type(item.bound, at))};
        // A type of its own can be asked for something made from a stand-in, as `i32: Mul(T)`
        if (!known.stand_in_within(subject) &&
            !known.stand_in_within(types::bound_interface(iface))) {
            continue;
        }
        if (!is_bound_kind(iface.get_kind())) { return {}; }
        comp::bounded_bodies{a_.comp_}.add_stand_in_fact(subject, iface);
    }

    // An unbounded type parameter stays duck-typed: its stand-in is dependent, its uses unjudged
    bool any_bounded{false};
    for (const auto stand_in : stand_ins) {
        auto& info{*comp::bounded_bodies{a_.comp_}.stand_in_of(*stand_in)};
        comp::bounded_bodies{a_.comp_}.set_dependent(info, info.bounds.empty());
        any_bounded = any_bounded || !info.dependent;
    }
    // A duck-typed body waits for a real type, though a type constructor's methods may have bounds
    const bool constructs{written_type(m, ret) == well_known::type_type};
    judged = judged || any_bounded || stand_ins.empty();
    if (!judged && !constructs) { return {}; }

    // A type constructor runs over the stand-ins, and the methods of what it makes are checked
    if (constructs) {
        const auto made{[&] -> result<operand> {
            const auto scope{a_.comptime_scope()};
            const auto running{a_.comp_.constructor_scope()};
            return a_.call_generic(g, std::move(args), at_fn, at_fn);
        }()};
        const auto known{made ? a_.comptime_value(*made) : stdx::none};
        if (!known || !a_.comp_.constants().is_type(*known)) { return {}; }
        comp::bounded_bodies{a_.comp_}.check_members(a_.comp_.constants().type_at(*known), judged);
        return {};
    }

    a_.placeholder_args_ = true;
    auto binding{TRY(a_.bind_generic(g, args, at_fn))};
    a_.placeholder_args_ = false;
    auto& fn{*TRY(comp::generics{a_.comp_}.instance_for(g, std::move(binding)))};
    fn.queued   = true;
    fn.analyzed = true;

    // The body is emitted into a function nothing keeps
    gir::module_t scratch{*g.owner->source, a_.comp_.arena(), a_.comp_.constants()};
    auto&         gir_fn{scratch.add_function(fn.symbol, *fn.type)};
    analyzer      body{a_.comp_, *g.owner, fn, gir_fn};
    if (fn.generator) { body.generate(*fn.generator); }
    return body.analyze_function();
}

auto bounded_bodies::exceeds_bounds(const types::type&        stand_in,
                                    std::string               message,
                                    const source&             src,
                                    stdx::option<std::string> needed) -> stdx::err<stop> {
    // A use inside a default helper is the caller's, made where it left the argument off
    if (const auto site{a_.comp_.check_site_here()}) {
        analyzer   at_site{a_.comp_, *site->u};
        const auto restore{a_.comp_.enter_check_site(stdx::none)};
        DISCARD(bounded_bodies{at_site}.exceeds_bounds(
            stand_in,
            fmt::format("{}, through the default arguments of '{}'", message, site->callee),
            site->at));
        DISCARD(a_.comp_.enter_check_site(restore));
        return stdx::err{stop::POISON};
    }
    const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(stand_in)};
    if (!info || !info->bound_at) {
        return a_.comp_.report(a_.u_, src, sema::error::BODY_EXCEEDS_BOUNDS, std::move(message));
    }

    std::vector<std::string> names;
    for (const auto bound : info->written) {
        names.emplace_back(fmt::format("'{}'", a_.comp_.ctx().type_display_name(*bound)));
    }
    const auto note{fmt::format("'{}' is bounded here by {}",
                                a_.comp_.ctx().type_display_name(stand_in),
                                fmt::join(names, ", "))};
    // The bound that would allow the use goes beside the ones the `where` clause wrote
    std::vector<diagnostic_fix> fixes;
    if (needed && info->owner == &a_.u_) {
        const auto bound{a_.comp_.span_of(*info->owner, *info->bound_at)};
        if (auto fix{sema::bound_fix(*a_.u_.source, bound, *needed)}) {
            fixes.emplace_back(std::move(*fix));
        }
    }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::BODY_EXCEEDS_BOUNDS,
                           std::move(message),
                           a_.comp_.located_note(*info->owner, *info->bound_at, note),
                           std::move(fixes));
}

auto bounded_bodies::follow_defaults(instance&        fn,
                                     std::string_view name,
                                     types::type&     returned,
                                     const source&    src) -> result<operand> {
    fn.queued   = true;
    fn.analyzed = true;

    // The helper only fills the defaults in, so its body is checked where the call was made
    const auto    callee{name};
    const auto    outer{a_.comp_.enter_check_site(
        a_.comp_.check_site_here() ? a_.comp_.check_site_here()
                                   : stdx::option<check_site>{check_site{&a_.u_, src, callee}})};
    gir::module_t scratch{*fn.owner->source, a_.comp_.arena(), a_.comp_.constants()};
    auto&         gir_fn{scratch.add_function(fn.symbol, *fn.type)};
    {
        analyzer body{a_.comp_, *fn.owner, fn, gir_fn};
        DISCARD(body.analyze_function());
    }
    DISCARD(a_.comp_.enter_check_site(outer));
    TRY(a_.require_runtime(src));
    return opaque_value(returned);
}

auto bounded_bodies::opaque_value(types::type& type) -> operand {
    if (type.get_kind() == types::type_kind::VOID_) { return a_.void_value(); }
    const gir::value slot{a_.builder_.emit_alloca(type), type};
    return operand{gir::value{a_.builder_.emit_load(slot, type), type}};
}

auto bounded_bodies::call_stand_in(const operand&             object,
                                   std::string_view           name,
                                   gsl::span<const ref>       args,
                                   const source&              src,
                                   stdx::option<types::type&> through)
    -> result<stdx::option<operand>> {
    const auto behind{stand_in_behind(a_.type_of(object))};
    if (!behind) { return stdx::option<operand>{}; }
    auto&      stand_in{*behind};
    const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(stand_in)};
    if (!info) { return stdx::option<operand>{}; }
    if (info->dependent) { return stdx::err{stop::POISON}; }

    // The method comes from one of the bounds, which its requirements are among
    stdx::option<nominal&> iface;
    stdx::option<inst_id>  func;
    stdx::option<inst_id>  closure;
    auto                   providers{info->bounds};
    std::ranges::copy(
        TRY(comp::impls{a_.comp_}.given_by_bounds(a_.u_, stand_in, info->bounds, name)),
        std::back_inserter(providers));
    for (const auto bound : providers) {
        // `I.f(x)` takes `f` from `I` alone
        if (through && bound.get() != &*through) { continue; }
        const auto n{a_.comp_.nominal_of(*bound)};
        if (!n) { continue; }
        const auto methods{comp::dyn{a_.comp_}.interface_methods(*n)};
        const auto found{std::ranges::find(methods, name, &interface_method::name)};
        if (found == methods.end()) { continue; }
        iface.emplace(*n);
        func.emplace(found->func);
        closure = found->closure;
        break;
    }
    if (!iface) {
        return exceeds_bounds(stand_in,
                              fmt::format("'{}' calls `{}` on '{}', which its bounds don't provide",
                                          info->generic,
                                          name,
                                          a_.comp_.ctx().type_display_name(stand_in)),
                              src);
    }

    // The call names the interface's method, which no one type's impl stands for here
    lsp_index{a_}.note_interface_method(src, *iface->owner, *func);

    // A method reading an associated item waits until the check knows those
    if (closure) { return stdx::err{stop::POISON}; }

    const auto&   owner{*iface->owner};
    const auto&   m{*owner.uir};
    record_reader rec{m, m.data_of(*func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    const auto    given_count{args.size() + 1};
    if (params.size() != given_count &&
        (params.size() < given_count || !fills_defaults(m, *func, given_count))) {
        return stdx::err{stop::POISON};
    }

    // The interface's own signature, read with `@This()` as the stand-in
    analyzer sig{a_.comp_, owner};
    sig.enter(member_context{.self_type = stand_in});
    gsl::not_null<const types::type*> receiver{&stand_in};
    {
        record_reader self{m, m.data_of(params.front()).pl.extra};
        self.skip_str().skip_body().skip_body();
        const auto bits{self.u32_field()};
        const auto how{static_cast<ast::type_modifier::modifier>(self.u32_field())};
        if ((bits & flags::PARAM_SELF) == 0) { return stdx::err{stop::POISON}; }
        // A by-value `self` takes the receiver, which the copy check then asks about
        if (a_.calling_) { a_.receiver_uses_.insert_or_assign(*a_.calling_, how); }
        const auto self_type{comp::members{a_.comp_}.self_param_type({.self_type = stand_in}, how)};
        if (!self_type) { return stdx::err{stop::POISON}; }
        sig.bind(params.front(), operand{gir::value{gir::local_id{}, *self_type}});
        receiver = self_type.get();
    }

    // Each argument is analyzed, so what it uses is checked too
    std::vector<gsl::not_null<types::type*>> given;
    for (usize i{0}; i < args.size(); ++i) {
        record_reader p{m, m.data_of(params[i + 1]).pl.extra};
        p.skip_str();
        auto&      written{*TRY(sig.signature_type(p.body_field(), m.src_of(params[i + 1])))};
        const auto arg{TRY(a_.resolve_value(args[i], src))};
        auto&      param_type{*TRY(a_.matched_type(written, arg, src))};
        given.emplace_back(&param_type);
        // A value passed for a `&T` parameter is borrowed where it lives
        if (param_type.get_kind() == types::type_kind::REFERENCE &&
            a_.type_of(arg).get_kind() != types::type_kind::REFERENCE) {
            a_.note_borrowed_argument(args[i]);
        }
        sig.bind(params[i + 1], operand{gir::value{gir::local_id{}, param_type}});
        DISCARD(TRY(a_.coerce_to(
            arg, param_type, src, {.what = use_site::kind::ARGUMENT, .arg_index = i + 1})));
    }
    for (const auto left_off : params | std::views::drop(given_count)) {
        record_reader p{m, m.data_of(left_off).pl.extra};
        p.skip_str();
        auto& type{*TRY(sig.signature_type(p.body_field(), m.src_of(left_off)))};
        given.emplace_back(&type);
        sig.bind(left_off, operand{gir::value{gir::local_id{}, type}});
    }

    TRY(check_argument_bounds(sig, *func, *info, given, name, src));

    auto& ret_type{*TRY(sig.signature_type(ret, m.src_of(*func)))};
    if (a_.calling_) {
        std::vector<gsl::not_null<const types::type*>> seen{receiver};
        seen.insert(seen.end(), given.begin(), given.end());
        a_.required_calls_.insert_or_assign(*a_.calling_,
                                            required_call{.owner     = &owner,
                                                          .func      = *func,
                                                          .params    = std::move(seen),
                                                          .result    = &ret_type,
                                                          .self_type = &stand_in});
    }
    TRY(a_.require_runtime(src));
    return stdx::option<operand>{opaque_value(ret_type)};
}

auto bounded_bodies::check_argument_bounds(analyzer&                                    sig,
                                           inst_id                                      func,
                                           const stand_in_info&                         info,
                                           gsl::span<const gsl::not_null<types::type*>> given_types,
                                           std::string_view                             name,
                                           const source& src) -> result<void> {
    const auto&   m{sig.mod()};
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    param_body{rec.body_field()};
    rec.skip_body().skip_body().skip_u32().skip_u32().skip_body();
    const auto bounds{impl_bounds_of(rec)};
    if (bounds.empty()) { return {}; }
    for (const auto inst : param_body) {
        if (m.tag_of(inst) != tag::param) { TRY(sig.prepare(inst)); }
    }

    // A bound counts the written parameters, which leave `self` out
    const auto& at{m.src_of(func)};
    for (const auto& bound : bounds) {
        if (bound.param >= given_types.size()) { return stdx::err{stop::POISON}; }
        const auto given{stand_in_behind(*given_types[bound.param])};
        const auto held{given ? comp::bounded_bodies{a_.comp_}.stand_in_of(*given) : stdx::none};
        if (!held || held->dependent) { continue; }
        for (const auto written : bound.interfaces) {
            auto& iface{*TRY(sig.resolve_type(written, at))};
            if (!is_bound_kind(iface.get_kind()) ||
                TRY(comp::conformance{a_.comp_}.implements(*given, iface))) {
                continue;
            }
            const auto& ctx{a_.comp_.ctx()};
            return exceeds_bounds(*given,
                                  fmt::format("'{}' passes '{}' to `{}`, which requires '{}: {}'",
                                              info.generic,
                                              ctx.type_display_name(*given),
                                              name,
                                              ctx.type_display_name(*given),
                                              ctx.type_display_name(iface)),
                                  src);
        }
    }
    return {};
}

auto bounded_bodies::stand_in_field(types::type& object, std::string_view name, const source& src)
    -> result<void> {
    const auto behind{stand_in_behind(object)};
    if (!behind) { return {}; }
    const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(*behind)};
    if (!info) { return {}; }
    if (info->dependent) { return stdx::err{stop::POISON}; }
    return exceeds_bounds(*behind,
                          fmt::format("'{}' reads `{}` of '{}', but a bounded type's bounds give "
                                      "it no fields",
                                      info->generic,
                                      name,
                                      a_.comp_.ctx().type_display_name(*behind)),
                          src);
}

auto bounded_bodies::stand_in_binary(inst_id        inst,
                                     tag            t,
                                     const operand& lhs,
                                     const operand& rhs,
                                     const source&  src) -> result<stdx::option<operand>> {
    auto&      lhs_type{a_.type_of(lhs)};
    auto&      rhs_type{a_.type_of(rhs)};
    const auto side{
        lhs_type.get_kind() == types::type_kind::STAND_IN   ? stdx::option<types::type&>{lhs_type}
        : rhs_type.get_kind() == types::type_kind::STAND_IN ? stdx::option<types::type&>{rhs_type}
                                                            : stdx::none};
    if (!side) { return stdx::option<operand>{}; }
    const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(*side)};
    if (!info) { return stdx::option<operand>{}; }
    if (info->dependent) { return stdx::err{stop::POISON}; }

    // Comparisons are backed by the comparison interfaces; nothing backs any other operator
    const bool equality{t == tag::cmp_eq || t == tag::cmp_ne};
    const bool ordering{t == tag::cmp_lt || t == tag::cmp_le || t == tag::cmp_gt ||
                        t == tag::cmp_ge};
    if (equality || ordering) {
        const auto needed{equality ? "PartialEquatable" : "PartialComparable"};
        auto&      iface{*TRY(a_.comp_.prelude_type(needed, a_.u_, src))};
        if (std::ranges::contains(info->bounds, gsl::not_null{&iface})) {
            TRY(a_.require_runtime(src));
            return stdx::option<operand>{opaque_value(a_.builtin(types::type_kind::BOOL))};
        }
        return exceeds_bounds(*side,
                              fmt::format("'{}' uses `{}` on '{}', which its bounds don't "
                                          "provide; `{}` needs '{}'",
                                          info->generic,
                                          spelled(t),
                                          a_.comp_.ctx().type_display_name(*side),
                                          spelled(t),
                                          needed),
                              src,
                              fmt::format("builtin.{}", needed));
    }

    operators ops{a_};
    if (const auto by_bounds{TRY(ops.promised(inst, t, lhs, rhs, src))}) { return by_bounds; }
    const bool borrowed{rhs_type.get_kind() == types::type_kind::REFERENCE};
    auto&      given{borrowed ? *types::pointee_of(rhs_type) : rhs_type};
    const bool typed{!a_.awaits_type(rhs) && !types::is_comptime_numeric(given.get_kind())};
    if (!typed) {
        return exceeds_bounds(*side,
                              fmt::format("'{}' uses `{}` on '{}' and a literal, which no bound "
                                          "of it takes",
                                          info->generic,
                                          operator_spelling(t),
                                          a_.comp_.ctx().type_display_name(*side)),
                              src);
    }
    const bool on_left{side.raw() == &lhs_type};
    const auto needed{on_left ? ops.bound_needed(t, *side, given) : std::string{}};
    return exceeds_operator(*side, *info, t, needed, src);
}

auto bounded_bodies::stand_in_unary(inst_id inst, tag t, const operand& value, const source& src)
    -> result<stdx::option<operand>> {
    const auto side{stand_in_behind(a_.type_of(value))};
    const auto info{side ? comp::bounded_bodies{a_.comp_}.stand_in_of(*side)
                         : stdx::option<stand_in_info&>{}};
    if (!info) { return stdx::option<operand>{}; }
    if (info->dependent) { return stdx::err{stop::POISON}; }
    operators ops{a_};
    if (const auto by_bounds{TRY(ops.promised(inst, t, value, stdx::none, src))}) {
        return by_bounds;
    }
    return exceeds_operator(*side, *info, t, ops.bound_needed(t, *side, stdx::none), src);
}

auto bounded_bodies::exceeds_operator(const types::type&   stand_in,
                                      const stand_in_info& info,
                                      tag                  t,
                                      const std::string&   needed,
                                      const source&        src) -> stdx::err<stop> {
    const auto shown{a_.comp_.ctx().type_display_name(stand_in)};
    if (needed.empty()) {
        return exceeds_bounds(stand_in,
                              fmt::format("'{}' uses `{}` on '{}', which its bounds don't provide",
                                          info.generic,
                                          operator_spelling(t),
                                          shown),
                              src);
    }
    return exceeds_bounds(stand_in,
                          fmt::format("'{}' uses `{}` on '{}', which its bounds don't provide; "
                                      "`{}` needs '{}'",
                                      info.generic,
                                      operator_spelling(t),
                                      shown,
                                      operator_spelling(t),
                                      needed),
                          src,
                          fmt::format("builtin.{}", needed));
}

} // namespace ghoti::sema::analysis
