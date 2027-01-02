#include "decls.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "attributes.hh"
#include "bounded_bodies.hh"
#include "callables.hh"
#include "conformance.hh"
#include "drops.hh"
#include "dyn.hh"
#include "frames.hh"
#include "generators.hh"
#include "generics.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "index.hh"
#include "members.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "modules.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types.hh"
#include "types/callables.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "unwrap.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

// The declaration flags Sema gives a meaning to
constexpr auto HANDLED_FLAGS{decl_flags::PUBLIC | decl_flags::PUBLIC_MODULE |
                             decl_flags::PUBLIC_PACKAGE | decl_flags::CONSTANT | decl_flags::LET |
                             decl_flags::MUT | decl_flags::COMPTIME | decl_flags::WEAK |
                             decl_flags::SYNTHESIZED | decl_flags::QUIET_DEPRECATION};

constexpr std::string_view GLOBAL_CONSTANT{
    "global variable initializer must be a constant expression"};

[[nodiscard]] auto is_comptime_only(const types::type& return_type) noexcept -> bool {
    return return_type.get_kind() == types::type_kind::TYPE ||
           types::is_comptime_numeric(return_type.get_kind());
}

// Whether `func` writes a `return`, `unreachable` or `@compileError` anywhere in its body, whose
// instructions all come before it
[[nodiscard]] auto writes_return(const module_t& m, inst_id func) -> bool {
    record_reader     rec{m, m.data_of(func).pl.extra};
    stdx::option<u32> first;
    for (const auto& part : {rec.body_field(), rec.body_field(), rec.body_field()}) {
        if (part.empty()) { continue; }
        const auto at{std::to_underlying(part.front())};
        first = first ? std::min(*first, at) : at;
    }

    for (u32 i{first.value_or(std::to_underlying(func))}; i < std::to_underlying(func); ++i) {
        const inst_id at{i};
        const auto    t{m.tag_of(at)};
        if (t == tag::ret || t == tag::ret_value || t == tag::ret_residual ||
            t == tag::ret_failure || t == tag::unreachable) {
            return true;
        }
        if (t == tag::builtin) {
            record_reader call{m, m.data_of(at).pl.extra};
            if (static_cast<syntax::builtin_t>(call.u32_field()) ==
                syntax::builtin_t::COMPILE_ERROR) {
                return true;
            }
        }
    }

    return false;
}

} // namespace

auto comp::decls::analyze_decl(const unit& u, decl_id decl, const source& use) -> result<operand> {
    // A revised module's declaration outside its changed bodies is its old unit's
    if (const auto [home, at]{c_.home_of(u, decl)}; home.get() != &u) {
        return analyze_decl(*home, at, use);
    }

    // A member of a type declared outside any call reads the type's namespace
    const auto owner{u.uir->decl_at(decl).owner};
    const auto scope{owner ? c_.existing_nominal(u, *owner) : stdx::none};

    // The declaration resolves the same in every call, so no call in progress owns its types
    const auto floor{std::exchange(c_.call_floor_, c_.calls_.size())};
    const auto restore{gsl::finally([&] { c_.call_floor_ = floor; })};
    return resolve_decl(
        u,
        decl,
        use,
        [&c = c_, &u, decl] -> decl_state& { return c.decls_[u.index][std::to_underlying(decl)]; },
        [&](analyzer& a) {
            if (scope) { a.enter(*scope); }
        });
}

auto comp::decls::analyze_member(nominal& n, decl_id decl, const source& use) -> result<operand> {
    // A type with captured values, as one written in a generic's body, reads them in its members
    if (!n.in_call && n.symbol_prefix.empty()) { return analyze_decl(*n.owner, decl, use); }
    return resolve_decl(
        *n.owner,
        decl,
        use,
        [&c = c_, &n, decl] -> decl_state& { return c.member_state(n, decl); },
        [&](analyzer& a) { a.enter(n); });
}

auto comp::decls::member_in_progress(nominal& n, decl_id decl) -> bool {
    const bool  shared{!n.in_call && n.symbol_prefix.empty()};
    const auto& state{shared ? c_.decls_[n.owner->index][std::to_underlying(decl)]
                             : c_.member_state(n, decl)};
    return state.status == decl_status::IN_PROGRESS;
}

auto comp::decls::analyze_impl_decl(impl_instance& applied, decl_id decl, const source& use)
    -> result<operand> {
    return resolve_decl(
        *applied.entry->owner,
        decl,
        use,
        [&c = c_, &applied, decl] -> decl_state& { return c.member_state(applied, decl); },
        [&](analyzer& a) {
            comp::impls{c_}.enter_impl(applied, a);
            // The clause held for this target, so reading it again reports nothing new
            if (const auto held{comp::impls{c_}.bounds_of(applied)}) { a.enter_bounds(*held); }
        });
}

template <typename State, typename Setup>
auto comp::decls::resolve_decl(
    const unit& u, decl_id decl, const source& use, State&& state_of, Setup&& setup)
    -> result<operand> {
    const auto& d{u.uir->decl_at(decl)};
    switch (state_of().status) {
    case decl_status::RESOLVED: return *state_of().value;
    case decl_status::FAILED:   return stdx::err{stop::POISON};
    case decl_status::IN_PROGRESS:
        return c_.report(
            u,
            use,
            sema::error::CYCLIC_DEPENDENCY,
            fmt::format("'{}' is used during its own resolution", u.uir->string(d.name)));
    case decl_status::UNRESOLVED: break;
    }

    if (c_.is_deferred_error(u, d)) {
        state_of().status = decl_status::FAILED;
        if (c_.speculating()) { c_.failed_decls_.emplace_back(state_of); }
        return c_.report(
            u, use, sema::error::COMPILE_ERROR_REACHED, c_.deferred_error_message(u, d));
    }

    state_of().status = decl_status::IN_PROGRESS;
    analyzer a{c_, u, decl};
    setup(a);
    // A declaration is compile-time code of its own, whatever reads it
    const auto folding{c_.folding_scope(false)};
    const auto own{c_.declaration_scope()};
    const auto depth{c_.runtime_depth_scope(0)};
    c_.initializers_.emplace_back(d.kind == decl_kind::VALUE);
    const auto value{analysis::decls{a}.analyze_decl(decl)};
    c_.initializers_.pop_back();

    // The analysis may have added states, so the entry is looked up again
    auto& state{state_of()};
    if (!value) {
        state.status = decl_status::FAILED;
        if (c_.speculating()) { c_.failed_decls_.emplace_back(state_of); }
        if (value.error() == stop::RUNTIME) {
            return c_.report_runtime_need(
                u,
                d.node ? source{*d.node} : use,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("'{}' can't be evaluated at compile time", u.uir->string(d.name)));
        }
        return stdx::err{value.error()};
    }

    state.status = decl_status::RESOLVED;
    state.value.emplace(*value);

    // A type declared here is named for the declaration and resolves its fields once the
    // declaration can be named by them. Named while other fields resolve, it may hold those types
    // by value, so its own wait for them
    if (const auto type{declared_type(u, d.value_body, *value)}) {
        c_.name_nominal(*type, u.uir->string(d.name));
        if (c_.resolving_fields()) {
            c_.pending_fields_.emplace_back<pending_fields>({.u = &u, .use = use, .type = &*type});
        } else {
            DISCARD(c_.require_fields(u, use, *type));
        }
    }

    return *value;
}

auto comp::decls::declared_type(const unit&                   u,
                                const stdx::option<body_ref>& body,
                                const operand&                value) -> stdx::option<types::type&> {
    const auto index{value.as_opt<ip::index>()};
    if (!index || !c_.constants().is_type(*index)) { return stdx::none; }
    auto&      type{c_.constants().type_at(*index)};
    const auto n{c_.nominal_of(type)};
    const auto insts{u.uir->body(body)};
    if (!n || n->owner->index != u.index || insts.empty() ||
        u.uir->tag_of(insts.back()) != tag::yield ||
        as_inst(u.uir->data_of(insts.back()).un.operand) != n->inst) {
        return stdx::none;
    }

    return type;
}

auto comp::decls::analyze_members(const unit& u, types::type& owner) -> void {
    const auto n{c_.nominal_of(owner)};
    if (!n || n->in_call || !n->symbol_prefix.empty()) { return; }
    if (owner.get_kind() == types::type_kind::INTERFACE) {
        comp::conformance{c_}.check_interface(*n);
        return;
    }

    // A derive is checked where its type is declared, not only where something compares it
    if (n->declaring_decl) {
        const auto written{u.uir->decl_at(*n->declaring_decl).node};
        const bool derives{std::ranges::any_of(c_.impls_, [&](const auto entry) {
            const auto node{u.uir->decl_at(entry->decl).node};
            return entry->owner.get() == &u && written && node &&
                   node->get_index() == written->get_index() && is_derived(*entry);
        })};
        if (derives) {
            DISCARD(comp::impls{c_}.scan_impls(owner));
            comp::impls{c_}.note_derived_defaults(owner);
        }
    }
    comp::impls{c_}.check_own_derives(owner);

    const auto ns{u.uir->namespace_of(n->inst)};
    if (!ns) { return; }
    for (const auto decl : ns->decls) {
        const auto& d{u.uir->decl_at(decl)};
        if (d.kind != decl_kind::VALUE || c_.is_deferred_error(u, d)) { continue; }
        const auto value{analyze_decl(u, decl, *d.node)};
        if (!value) { continue; }
        comp::bounded_bodies{c_}.note_if_generic(*value);
        if (const auto nested{declared_type(u, d.value_body, *value)}) {
            analyze_members(u, *nested);
        }
    }
}

auto comp::decls::symbol_for(const unit& u, decl_id decl, const source& src, bool function)
    -> result<std::string> {
    const auto& d{u.uir->decl_at(decl)};
    std::string name{u.uir->string(d.name)};

    // A name declared with storage in more than one scope is qualified by the scope declaring it,
    // unless an outside contract fixes it or it is the program's entry point
    const bool fixed{d.has(decl_flags::EXTERN) || d.has(decl_flags::EXPORT) ||
                     d.has(decl_flags::WEAK) || d.link_name.len != 0};
    const bool entry{u.source.get() == c_.prog_.root.get() && !d.owner &&
                     name == c_.ctx_.user_main_name};
    c_.naming_.emplace_back(u.index, decl);
    const auto named{gsl::finally([this] { c_.naming_.pop_back(); })};
    auto       symbol{!fixed && !entry && (u.late || TRY(collides(name, function)))
                          ? fmt::format("m{}.{}", scope_number(u, d.owner), name)
                          : name};

    // Two exports giving the linker one name would define it twice
    if (d.has(decl_flags::EXPORT)) {
        const std::string linked{d.link_name.len != 0 ? std::string{u.uir->string(d.link_name)}
                                                      : symbol};

        // As with `@export`, a module declaring `main` has its entry point already
        const auto& root{u.uir->root_namespace().decls};
        if (linked == "main" && name != "main" && std::ranges::any_of(root, [&](decl_id id) {
                return u.uir->string(u.uir->decl_at(id).name) == "main";
            })) {
            return c_.report(u,
                             src,
                             sema::error::TYPE_MISMATCH,
                             fmt::format("'{}' can't be exported as 'main' because this module "
                                         "already declares 'main'",
                                         name));
        }

        const auto [at, first]{c_.exported_names_.try_emplace(linked, u.index, decl)};
        if (!first && at->second != std::pair{u.index, decl} &&
            c_.share_program(u, *c_.units_[at->second.first])) {
            const auto& owner{*c_.units_[at->second.first]};
            const auto  node{owner.uir->decl_at(at->second.second).node};
            return c_.report(u,
                             src,
                             sema::error::DUPLICATE_SYMBOL,
                             fmt::format("The symbol '{}' is already exported", linked),
                             node ? stdx::option<diagnostic_note>{c_.located_note(
                                        owner, source{*node}, "the first export is here")}
                                  : stdx::none);
        }
    }

    // Only a name an outside contract fixes can meet another declaration's
    const auto [it, fresh]{c_.symbols_.try_emplace(symbol, u.index, decl)};
    if (!fresh && it->second != std::pair{u.index, decl}) {
        const auto& owner{*c_.units_[it->second.first]};
        // Local-type members aren't in declared names; sibling programs don't clash (scope tells)
        if ((!fixed && !entry) || !c_.share_program(u, owner)) {
            symbol = fmt::format("m{}.{}", scope_number(u, d.owner), name);
            c_.symbols_.try_emplace(symbol, u.index, decl);
            return symbol;
        }
        // A weak declaration of `builtin` is there to be replaced, whichever is analyzed first
        const auto replaceable{[&](const unit& of, decl_id id) {
            return comp::dyn{c_}.is_builtin_unit(of) && of.uir->decl_at(id).has(decl_flags::WEAK);
        }};
        if (replaceable(owner, it->second.second) || replaceable(u, decl)) { return symbol; }

        const auto node{owner.uir->decl_at(it->second.second).node};
        return c_.report(u,
                         src,
                         sema::error::DUPLICATE_SYMBOL,
                         fmt::format("Another declaration already defines the symbol '{}'", symbol),
                         node ? stdx::option<diagnostic_note>{c_.located_note(
                                    owner, source{*node}, "the other declaration is here")}
                              : stdx::none);
    }

    return symbol;
}

auto comp::decls::scoped_symbol(const unit&           scope,
                                stdx::option<inst_id> owner,
                                std::string_view      name) -> result<std::string> {
    std::string plain{name};
    if (!scope.late && !TRY(collides(plain, true))) { return plain; }
    return fmt::format("m{}.{}", scope_number(scope, owner), name);
}

auto comp::decls::scope_number(const unit& u, stdx::option<inst_id> owner) -> u32 {
    const u64 key{
        (static_cast<u64>(u.index) << 32U) |
        owner.transform([](inst_id i) { return u64{std::to_underlying(i)} + 1; }).value_or(0)};
    const auto next{static_cast<u32>(c_.scope_numbers_.size())};
    return c_.scope_numbers_.try_emplace(key, next).first->second;
}

auto comp::decls::collides(const std::string& name, bool function) -> result<bool> {
    auto&      names{*TRY(c_.declared_names())};
    const auto found{names.candidates.find(name)};
    if (found == names.candidates.end() || names.weak.contains(name)) { return false; }

    // A declaration that may lack storage only counts once its value shows it has some, while one
    // being named has storage since its symbol is asked for
    const auto is_named{[&](const name_candidate& c) {
        return std::ranges::contains(c_.naming_, std::pair{c.unit, c.decl});
    }};
    u32        count{0};
    for (const auto& c : found->second) { count += c.certain || is_named(c) ? 1 : 0; }
    if (count > 1 || found->second.size() < 2) { return count > 1; }
    for (const auto& c : found->second) {
        if (c.certain || is_named(c)) { continue; }
        const auto& u{*c_.units_[c.unit]};
        // A `const` still resolving is on the way to what is being named
        const auto& state{c_.decls_[c.unit][std::to_underlying(c.decl)]};
        if (state.status == decl_status::IN_PROGRESS) {
            count += function ? 0 : 1;
            continue;
        }

        // A candidate that can't be resolved yet is resolved again at its next use
        const auto before{c_.speculate()};
        const auto probed{analyze_decl(u, c.decl, *u.uir->decl_at(c.decl).node)};
        auto&      probed_state{c_.decls_[c.unit][std::to_underlying(c.decl)]};
        if (!probed) {
            c_.abandon(before);
            probed_state.status = decl_status::UNRESOLVED;
            probed_state.value.reset();
            count += function ? 0 : 1;
            continue;
        }

        // A value is a global wherever it is used, while a function, type or module isn't one
        const auto known{probed->as_opt<ip::index>()};
        const bool names_value{!probed->is<function_ref>() && !probed->is<generic_ref>() &&
                               !probed->is<module_ref>() &&
                               !(known && c_.constants().is_type(*known))};
        count += probed_state.has_storage || names_value ? 1 : 0;
    }

    return count > 1;
}

auto compilation::declared_names() -> result<gsl::not_null<scoped_names*>> {
    if (declared_names_ && names_scanned_) { return &declared_names_.value(); }
    // A layer adds its own units and impls to the names its parent found
    auto& names{declared_names_ ? *declared_names_ : declared_names_.emplace()};
    names_scanned_ = true;
    const auto first_unit{std::exchange(names_units_, units_.size())};
    const auto first_impl{std::exchange(names_impls_, impls_.size())};
    const auto note{[&](const unit& u, decl_id decl, bool certain) {
        names.candidates[std::string{u.uir->string(u.uir->decl_at(decl).name)}].emplace_back(
            name_candidate{.unit = u.index, .decl = decl, .certain = certain});
    }};

    const auto scan{[&](this const auto& self, const unit& u, decl_id decl) -> void {
        // A function or `let mut` always has storage, a `const` only when its value isn't a type
        const auto& d{u.uir->decl_at(decl)};
        // An `extern` keeps its declared name in the GIR, so a definition of the name moves aside
        if (d.kind == decl_kind::VALUE && d.has(decl_flags::EXTERN) && !d.value_body) {
            note(u, decl, true);
            return;
        }
        if (d.kind != decl_kind::VALUE || !d.value_body) { return; }
        const auto name{u.uir->string(d.name)};
        if (d.has(decl_flags::WEAK)) { names.weak.emplace(name); }
        if (declares_function(u, d) || d.has(decl_flags::MUT)) {
            note(u, decl, true);
            return;
        }

        const auto owner{comp::decls{*this}.declared_nominal(u, d)};
        if (!owner) {
            note(u, decl, false);
            return;
        }

        // an aggregate's members are declared in a scope of their own
        if (u.uir->tag_of(*owner) == tag::interface_decl) { return; }
        if (const auto ns{u.uir->namespace_of(*owner)}) {
            for (const auto member : ns->decls) { self(u, member); }
        }
    }};
    for (usize i{first_unit}; i < names_units_; ++i) {
        const auto& u{*units_[i]};
        for (const auto decl : u.uir->root_namespace().decls) { scan(u, decl); }
    }

    // An impl's methods are its interface's, or its own when it implements none
    for (usize i{first_impl}; i < names_impls_; ++i) {
        const auto  entry{impls_[i]};
        const auto& u{*entry->owner};
        if (record_reader params{*u.uir, u.uir->data_of(entry->inst).pl.extra};
            !params.body_field().empty() || is_derived(*entry)) {
            continue;
        }

        // An impl of something not an interface reports itself and declares nothing
        const auto implemented{comp::impls{*this}.impl_interface(*entry)};
        if (!implemented) { continue; }
        if (const auto iface{*implemented}) {
            const auto n{nominal_of(*iface)};
            ASSERT(n, "Sema declares every nominal type it reaches");
            for (const auto& method : comp::dyn{*this}.interface_methods(*n)) {
                names.candidates[std::string{method.name}].emplace_back(
                    name_candidate{.unit = u.index, .decl = entry->decl, .certain = true});
            }

            continue;
        }

        if (const auto ns{u.uir->namespace_of(entry->inst)}) {
            for (const auto member : ns->decls) {
                const auto& d{u.uir->decl_at(member)};
                if (d.kind == decl_kind::VALUE && declares_function(u, d)) {
                    note(u, member, true);
                }
            }
        }
    }

    return &names;
}

auto compilation::declares_function(const unit& u, const decl& d) -> bool {
    const auto body{u.uir->body(d.value_body)};
    if (body.empty() || u.uir->tag_of(body.back()) != tag::yield) { return false; }
    const auto yielded{as_inst(u.uir->data_of(body.back()).un.operand)};
    return yielded &&
           (u.uir->tag_of(*yielded) == tag::func || u.uir->tag_of(*yielded) == tag::closure);
}

auto comp::decls::declared_nominal(const unit& u, const decl& d) -> stdx::option<inst_id> {
    const auto body{u.uir->body(d.value_body)};
    if (body.empty() || u.uir->tag_of(body.back()) != tag::yield) { return stdx::none; }
    const auto yielded{as_inst(u.uir->data_of(body.back()).un.operand)};
    if (!yielded) { return stdx::none; }
    switch (u.uir->tag_of(*yielded)) {
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl: return yielded;
    default:                  return stdx::none;
    }
}

auto holds_types(const types::type& type) -> bool {
    // A type reaches itself through a slice of its own kind, so each is looked at once
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
    std::vector<gsl::not_null<const types::type*>>                  pending{&type};
    const auto push_fields{[&](const auto& fields) {
        for (const auto field : fields) {
            if (field) { pending.emplace_back(field.get()); }
        }
    }};
    while (!pending.empty()) {
        const auto& at{*pending.back()};
        pending.pop_back();
        if (!seen.insert(&at).second) { continue; }
        if (at.get_kind() == types::type_kind::TYPE) { return true; }

        if (const auto arr{at.get_data().as_opt<types::array>()}) {
            pending.emplace_back(&arr->underlying);
        } else if (const auto s{at.get_data().as_opt<types::slice>()}) {
            pending.emplace_back(&s->underlying);
        } else if (const auto st{at.get_data().as_opt<types::struct_t>()}) {
            push_fields(st->fields);
        } else if (const auto ut{at.get_data().as_opt<types::union_t>()}) {
            push_fields(ut->fields);
        }
    }
    return false;
}

auto comp::decls::linkage_of(const decl& d) noexcept -> gir::linkage {
    if (d.has(decl_flags::EXPORT)) { return gir::linkage::EXPORT; }
    if (d.access() != ast::access_level::FILE) { return gir::linkage::PUBLIC; }
    if (d.has(decl_flags::EXTERN)) { return gir::linkage::EXTERN; }
    return gir::linkage::INTERNAL;
}

auto comp::decls::member_linkage(const unit& u, const decl& d, const member_context& member)
    -> gir::linkage {
    // An impl's methods and an interface's defaults stay internal whatever their visibility
    const bool in_impl{d.owner && u.uir->tag_of(*d.owner) == tag::impl_decl};
    const bool in_instance{member.scope && member.scope->in_call};
    if (in_impl || in_instance || !member.symbol.empty()) { return gir::linkage::INTERNAL; }
    return linkage_of(d);
}

auto comp::decls::supports_callconv(ast::calling_convention conv) const -> bool {
    const auto arch{c_.ctx_.target_info.facts.arch};
    switch (conv) {
    case ast::calling_convention::SYSV:
    case ast::calling_convention::WIN64:        return arch == "x86_64";
    case ast::calling_convention::X86_STDCALL:
    case ast::calling_convention::X86_FASTCALL: return arch == "x86" || arch == "x86_64";
    case ast::calling_convention::AAPCS:        return arch == "arm" || arch == "thumb";
    default:                                    return true;
    }
}

auto compilation::declare_function(const unit&           u,
                                   decl_id               decl,
                                   inst_id               func,
                                   const member_context& member) -> result<operand> {
    PROFILE_FUNCTION();
    const auto&   m{*u.uir};
    const auto&   d{m.decl_at(decl)};
    const auto&   src{m.src_of(func)};
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    const auto    fn_body{rec.body_field()};
    const auto    conv{static_cast<ast::calling_convention>(rec.u32_field())};
    const auto    fn_flags{rec.u32_field()};
    const auto    attrs{rec.body_field()};
    const auto    bound_count{rec.count()};
    if (!comp::decls{*this}.supports_callconv(conv)) {
        return report(u,
                      src,
                      sema::error::TYPE_MISMATCH,
                      fmt::format("`callconv(.{})` is not supported on the current target",
                                  ast::calling_convention_name(conv)));
    }

    // A bodyless method is only an interface's, which declares it without analyzing it here
    const bool takes_self{std::ranges::any_of(params, [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body().skip_body();
        return (p.u32_field() & flags::PARAM_SELF) != 0;
    })};
    if ((fn_flags & flags::BODYLESS) != 0 && takes_self) {
        return report(u,
                      src,
                      sema::error::FUNCTION_DECLARATION_MISSING_BODY,
                      std::string{messages::METHOD_WITHOUT_BODY});
    }

    // A bodyless literal written as a value is the function type it spells
    const bool type_expr{(fn_flags & flags::BODYLESS) != 0 && (fn_flags & flags::TYPE_EXPR) != 0};
    const bool has_pack{std::ranges::any_of(params, [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body().skip_body();
        return (p.u32_field() & flags::PARAM_PACK) != 0;
    })};
    if (type_expr && has_pack) {
        return report(u,
                      src,
                      sema::error::MALFORMED_PACK_USE,
                      "a parameter pack cannot appear in a `fn(...): type` value expression");
    }
    if (type_expr && bound_count == 0 && !comp::generics{*this}.is_generic(u, func)) {
        return comp::decls{*this}.function_type_of(u, func, member);
    }

    if ((fn_flags & flags::BODYLESS) != 0) {
        return report(u,
                      src,
                      sema::error::FUNCTION_DECLARATION_MISSING_BODY,
                      "A function needs a body, unless it is an `extern` declaration");
    }

    // `@[testing]` only lets the body use the test builtins
    constexpr auto DEFINED_FLAGS{flags::EXPLICIT_CONV | flags::TESTING | flags::VARIADIC |
                                 flags::HAS_ERRDEFER | flags::GENERATOR | flags::ASYNC};
    ASSERT((fn_flags & ~DEFINED_FLAGS) == 0,
           "AstGen rejects a body on an extern, erased or `impl` function type");

    // A C-variadic function takes its extra arguments as a C function does
    const bool variadic{(fn_flags & flags::VARIADIC) != 0};
    if (variadic && (bound_count != 0 || comp::generics{*this}.is_generic(u, func))) {
        return report(u,
                      src,
                      sema::error::MALFORMED_PACK_USE,
                      "A generic function can't be C-variadic; take a parameter pack instead");
    }

    const bool generator{(fn_flags & flags::GENERATOR) != 0};
    const bool async_fn{(fn_flags & flags::ASYNC) != 0};
    if (const auto kind{frame_kind_of(*u.uir, func)}; variadic && kind) {
        return report(u,
                      src,
                      sema::error::MALFORMED_PACK_USE,
                      fmt::format("{} `{} fn` can't be C-variadic, since its body runs after the "
                                  "call returns; take a parameter pack instead",
                                  *kind == frame_kind::GEN ? "A" : "An",
                                  keywords_of(*kind)));
    }

    if (bound_count != 0 || comp::generics{*this}.is_generic(u, func)) {
        return comp::generics{*this}.declare_generic(u, decl, func, member);
    }

    analyzer sig{*this, u};
    sig.enter(member);
    std::vector<gsl::not_null<types::type*>>   param_types;
    stdx::option<ast::type_modifier::modifier> self_modifier;
    bool                                       takes_comptime{false};
    for (const auto param : params) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str();
        const auto type_body{p.body_field()};
        p.skip_body(); // A default is for the calls that leave it off
        const auto  param_flags{p.u32_field()};
        const auto  modifier{p.u32_field()};
        const auto& param_src{m.src_of(param)};
        ASSERT((param_flags & (flags::PARAM_COMPTIME | flags::PARAM_PACK)) == 0,
               "a function with a comptime or pack parameter is declared as a generic");

        if ((param_flags & flags::PARAM_SELF) != 0) {
            const auto mod_kind{static_cast<ast::type_modifier::modifier>(modifier)};
            const auto self{comp::members{*this}.self_param_type(member, mod_kind)};
            if (!self) {
                return report(u,
                              param_src,
                              sema::error::ILLEGAL_SELF_PARAMETER,
                              "Self parameters may only be used inside member functions");
            }
            self_modifier.emplace(mod_kind);
            sig.bind(param, operand{gir::value{gir::local_id{}, *self}});
            param_types.emplace_back(self.get());
            continue;
        }

        ASSERT(modifier == 0, "AstGen gives only a `self` parameter a modifier");
        auto& type{*TRY(sig.signature_type(type_body, param_src))};
        TRY(type_checks{sig}.check_param(type, param_src));
        // A ctor instance's method taking an untyped number runs only at compile time, if at all
        const bool is_void{type.get_kind() == types::type_kind::VOID_};
        const bool instance_member{!member.symbol_prefix.empty()};
        const bool never{type.get_kind() == types::type_kind::NORETURN};
        if (instance_member && (types::only_at_comptime(type) || never)) {
            takes_comptime = true;
        } else if ((!types::is_value_type(type.get_kind()) && !is_void) ||
                   types::is_comptime_numeric(type.get_kind())) {
            return report(u,
                          param_src,
                          sema::error::COMPILE_TIME_ONLY_VALUE,
                          fmt::format("'{}' only exists at compile time; mark the parameter "
                                      "`comptime`",
                                      ctx_.type_display_name(type)));
        }

        // A later type may ask a parameter's type but never its value
        sig.bind(param, operand{gir::value{gir::local_id{}, type}});
        param_types.emplace_back(&type);
    }

    auto bounds{member.bounds};

    // With no parameter to bind, a `where` clause is checked once, where the function is
    stdx::option<where_failure> unmet;
    if (const auto wheres{func_where(m, func)}; !wheres.empty()) {
        // A method made for one of many types may not hold for this one, where nothing may use it
        const bool made{member.on_use || !member.symbol_prefix.empty() || !member.symbol.empty() ||
                        !member.captures.empty()};
        unmet = TRY(where{sig}.failed_where_item(wheres));
        if (unmet && !made) {
            return report(u,
                          unmet->at,
                          sema::error::UNMET_BOUND,
                          unmet->says.value_or(fmt::format("'{}' requires {}, which doesn't hold",
                                                           m.string(d.name),
                                                           unmet->item)));
        }
        if (!unmet) { bounds = bounds_within(bounds, TRY(where{sig}.held_bounds(wheres))); }
    }

    // One with no use may ask of its types what they don't have, in its result too
    auto& written_return{unmet ? ctx_.get_builtin_resolved_type(types::type_kind::VOID_)
                               : *TRY(sig.signature_type(ret, src))};
    stdx::option<generator_info&> gen;
    if (generator || async_fn) {
        const auto kind{generator && async_fn ? frame_kind::STREAM
                        : async_fn            ? frame_kind::ASYNC
                                              : frame_kind::GEN};
        gen = *TRY(comp::generators{*this}.make_generator(
            sig, u, m.string(d.name), written_return, kind, src));
    }
    auto& return_type{gen ? *gen->type : written_return};
    TRY(type_checks{sig}.check_return(return_type, src));

    // An `errdefer` runs on a failure, which only a `Rewrappable` result can carry and only an
    // `Unwrappable` one can be tested for
    if (!unmet && (fn_flags & flags::HAS_ERRDEFER) != 0 && !written_return.is_generic_value() &&
        written_return.get_kind() != types::type_kind::AUTO) {
        using opt_view = stdx::option<std::string_view>;
        const auto missing{
            !TRY(unwrap{sig}.is_rewrappable(written_return, src))   ? opt_view{"Rewrappable"}
            : !TRY(unwrap{sig}.is_unwrappable(written_return, src)) ? opt_view{"Unwrappable"}
                                                                    : stdx::none};
        if (missing) {
            return report(u,
                          src,
                          sema::error::ERRDEFER_IN_INFALLIBLE_FN,
                          fmt::format("errdefer can only be used in a {} a fallible type, but "
                                      "'{}' does not implement 'builtin.{}'",
                                      (fn_flags & flags::GENERATOR) != 0 ? "generator yielding"
                                                                         : "function returning",
                                      ctx_.type_display_name(written_return),
                                      *missing));
        }
    }

    // A `mut?` result takes its mutability from a `mut?` parameter, so it needs one
    const bool poly_self{self_modifier &&
                         (*self_modifier == ast::type_modifier::modifier::POLY_REF ||
                          *self_modifier == ast::type_modifier::modifier::POLY_PTR)};
    if (holds_poly(return_type) && !poly_self &&
        std::ranges::none_of(param_types, [](const auto& t) { return carries_poly(*t); })) {
        return report(u,
                      src,
                      sema::error::ILLEGAL_POLY_MUTABILITY,
                      "A `mut?` result needs a `mut?` parameter to take its mutability from");
    }

    const bool returns_comptime{is_comptime_only(return_type)};
    const bool comptime_only{returns_comptime || takes_comptime ||
                             types::holds_type_values(return_type)};
    const bool infers_return{return_type.get_kind() == types::type_kind::AUTO};

    // A compile-time-only result never reaches the runtime check for a missing `return`
    if (returns_comptime && !writes_return(m, func)) {
        return report(u,
                      src,
                      sema::error::RETURN_TYPE_MISMATCH,
                      fmt::format("Function returning '{}' never returns a value",
                                  ctx_.type_display_name(return_type)));
    }
    const bool no_value{return_type.get_kind() == types::type_kind::VOID_ ||
                        return_type.get_kind() == types::type_kind::NORETURN};
    if (!no_value && !comptime_only && !infers_return &&
        (!types::is_value_type(return_type.get_kind()) ||
         types::is_comptime_numeric(return_type.get_kind()))) {
        return report(u,
                      src,
                      sema::error::COMPILE_TIME_ONLY_VALUE,
                      fmt::format("A function can't return '{}' at runtime",
                                  ctx_.type_display_name(return_type)));
    }

    const auto span{ctx_.pool.get_many_unsafe(param_types.size())};
    for (usize i{0}; i < param_types.size(); ++i) { span[i] = param_types[i]; }
    auto& fn_type{ctx_.get_function(span, return_type, variadic, conv, false)};
    if (const auto problem{d.has(decl_flags::EXPORT) ? unmodeled_c_abi(ctx_, fn_type)
                                                     : stdx::none}) {
        return report(u, src, sema::error::UNSUPPORTED_TARGET, *problem);
    }

    // A non-generic function's attributes are known before its body, for `@typeInfo`
    auto folded{TRY(attributes{sig}.fold_attributes(
        attrs,
        {
            .target = ast::attribute_target::FN,
            // One with no use here has no type for its result
            .returns_void = !unmet && return_type.get_kind() == types::type_kind::VOID_,
            .declared_by =
                declares_literal(m, d, func) ? stdx::option<const uir::decl&>{d} : stdx::none,
        }))};

    // A body that starts with `@branchHint(.cold)` makes its function cold
    folded.cold = sig.branch_hint_of(fn_body) == ast::branch_hint::COLD;

    auto  symbol{TRY(comp::members{*this}.member_symbol(u, decl, func, member))};
    auto& fn{*instances_.emplace_back(arena_.make<instance>(instance{
        .owner         = units_[u.index],
        .decl          = decl,
        .func          = func,
        .symbol        = std::move(symbol),
        .type          = &fn_type,
        .params        = std::move(param_types),
        .return_type   = &return_type,
        .linkage       = comp::decls{*this}.member_linkage(u, d, member),
        .weak          = d.has(decl_flags::WEAK),
        .queued        = false,
        .comptime_only = comptime_only,
        .bindings      = {},
        .infers_return = infers_return,
        .source_name   = {},
        .captures      = member.captures,
        .pack_captures = member.pack_captures,
        .self_type     = member.self_type,
        .self_modifier = self_modifier,
        .scope         = member.scope,
        .impl          = member.impl,
        .bounds        = bounds,
        .attributes    = folded,
        .generator     = gen,
        .unmet         = std::move(unmet),
    }))};
    fn.self_capture = member.self_capture;
    if (gen) { comp::generators{*this}.settle_on_demand(fn); }
    if (!member.on_use && !fn.unmet) { request_body(fn); }
    return function_ref{&fn};
}

auto comp::decls::function_type_of(const unit& u, inst_id func, const member_context& member)
    -> result<operand> {
    const auto&   m{*u.uir};
    const auto&   src{m.src_of(func)};
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    rec.skip_body();
    const auto conv{static_cast<ast::calling_convention>(rec.u32_field())};
    const auto fn_flags{rec.u32_field()};
    analyzer   sig{c_, u};
    sig.enter(member);

    std::vector<gsl::not_null<types::type*>> param_types;
    for (const auto param : params) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str();
        const auto type_body{p.body_field()};
        if ((p.skip_body().u32_field() & flags::PARAM_SELF) != 0) {
            return c_.report(
                u,
                m.src_of(param),
                sema::error::ILLEGAL_SELF_PARAMETER,
                "A function type has no `self`; name the parameter and write its type");
        }
        param_types.emplace_back(TRY(sig.signature_type(type_body, m.src_of(param))));
        TRY(type_checks{sig}.check_passable(*param_types.back(), m.src_of(param)));
        // A later type may ask a parameter's type but never its value
        sig.bind(param, operand{gir::value{gir::local_id{}, *param_types.back()}});
    }

    auto& return_type{*TRY(sig.signature_type(ret, src))};
    TRY(type_checks{sig}.check_passable(return_type, src));
    const auto span{c_.ctx_.pool.get_many_unsafe(param_types.size())};
    for (usize i{0}; i < param_types.size(); ++i) { span[i] = param_types[i]; }
    if ((fn_flags & flags::EXTERN_FN) == 0 && (fn_flags & flags::EXPLICIT_CONV) != 0) {
        return c_.report(u,
                         src,
                         sema::error::CALLCONV_REQUIRES_EXTERN_FN,
                         "`callconv(...)` only applies to an `extern fn(...)` type; `fn(...)` has "
                         "ghoti's own calling convention");
    }
    if ((fn_flags & flags::EXTERN_FN) != 0 && (fn_flags & flags::EXPLICIT_CONV) != 0 &&
        conv == ast::calling_convention::AUTO) {
        return c_.report(u, src, sema::error::EXTERN_FN_AUTO_CALLCONV, std::string{EXTERN_FN_AUTO});
    }
    return operand{
        c_.ctx_.get_function(span, return_type, (fn_flags & flags::VARIADIC) != 0, conv, false)
            .get_ip_index()};
}

auto comp::decls::declare_extern(const unit& u, decl_id decl, types::type& type)
    -> result<operand> {
    const auto&       m{*u.uir};
    const auto&       d{m.decl_at(decl)};
    const auto&       sig{type.get_data().as<types::function>()};
    const std::string name{m.string(d.name)};
    const auto        target{d.extern_target.len != 0 ? std::string{m.string(d.extern_target)}
                                                      : std::string{"c"}};
    auto&             gir_fn{c_.gir_.add_function(
        name, type, false, false, sig.is_variadic, gir::linkage::EXTERN, target)};
    gir_fn.set_link_name(d.link_name.len != 0 ? std::string{m.string(d.link_name)} : name);
    gir_fn.set_calling_conv(sig.conv);
    gir_fn.set_weak(d.has(decl_flags::WEAK));
    std::vector<gsl::not_null<types::type*>> params;
    for (usize i{0}; i < sig.params.size(); ++i) {
        DISCARD(gir_fn.add_param(fmt::format("param.{}", i), *sig.params[i]));
        params.emplace_back(sig.params[i]);
    }

    // Its body is the linker's, so nothing is queued for it
    auto& fn{*c_.instances_.emplace_back(c_.arena_.make<instance>(instance{
        .owner         = c_.units_[u.index],
        .decl          = decl,
        .func          = inst_id{0},
        .symbol        = name,
        .type          = &type,
        .params        = std::move(params),
        .return_type   = &sig.return_type,
        .linkage       = gir::linkage::EXTERN,
        .weak          = d.has(decl_flags::WEAK),
        .queued        = true,
        .comptime_only = false,
        .bindings      = {},
        .infers_return = false,
        .analyzed      = true,
    }))};
    return function_ref{&fn};
}

auto decls::comptime_global(const decl& d, const source& src) -> result<operand> {
    stdx::option<types::type&> declared;
    if (d.type_body) { declared.emplace(*TRY(a_.eval_type(a_.mod().body(d.type_body), src))); }

    const auto scope{a_.comptime_scope()};
    auto       value{TRY(a_.eval_comptime(a_.mod().body(d.value_body)))};
    if (declared) {
        value = TRY(a_.coerce_to(value, *declared, src, {.what = use_site::kind::STORE}));
    }

    // Writes need a type to hold, which a bare `undefined` doesn't give
    if (!declared && a_.type_of(value).get_kind() == types::type_kind::UNDEFINED) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "A `comptime let mut` set to `undefined` needs a type written");
    }
    const auto known{a_.comptime_value(value)};
    if (!known) {
        return a_.comp_.report_runtime_need(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, std::string{GLOBAL_CONSTANT});
    }

    // Any compile-time evaluation of the program may write it
    auto place{a_.comp_.new_alloc({
        .type                = a_.type_of(value),
        .contents            = {.whole = *known, .parts = {}},
        .frame               = a_.frame_,
        .runtime_depth       = 0,
        .keeps_comptime_type = true,
        .lasting             = true,
    })};
    place.borrowed = true;
    return place;
}

auto decls::analyze_decl(decl_id decl) -> result<operand> {
    const auto value{decl_value(decl)};
    if (value && a_.comp_.indexing(a_.u_)) {
        if (const auto node{a_.mod().decl_at(decl).node}) {
            lsp_index{a_}.note_type_at(source{*node}, *value);
            lsp_index{a_}.note_value(*node, *value);
        }
    }

    return value;
}

auto decls::decl_value(decl_id decl) -> result<operand> {
    PROFILE_FUNCTION();
    const auto& d{a_.mod().decl_at(decl)};
    ASSERT(d.node, "a module-level declaration has a source node");
    const source src{*d.node};
    if (d.kind == decl_kind::IMPORT) {
        return comp::modules{a_.comp_}.import_target(a_.u_, *d.import, a_.mod().string(d.name));
    }

    // An `extern` function or global is declared with its type only for the linker to find
    if (d.has(decl_flags::EXTERN) && !d.value_body && d.type_body) {
        const auto unhandled{d.flags &
                             ~(HANDLED_FLAGS | decl_flags::EXTERN | decl_flags::THREADLOCAL)};
        auto&      type{a_.comp_.c_side(*TRY(a_.eval_type(a_.mod().body(*d.type_body), src)))};
        TRY(type_checks{a_}.check_extern_scalars(type, src));
        TRY(type_checks{a_}.check_extern_type(type, src));
        TRY(type_checks{a_}.check_c_abi_model(type, src));
        ASSERT(unhandled == decl_flags::NONE,
               "the parser allows one ABI modifier on a declaration");

        if (type.get_kind() != types::type_kind::FUNCTION) {
            auto       value{TRY(declare_extern_global(decl, type, src))};
            const auto attrs{TRY(attributes{a_}.decl_attributes(d, value))};
            const auto symbol{value.as<global_ref>().symbol};
            for (const auto g : a_.comp_.gir().get_globals()) {
                if (g->name != symbol) { continue; }
                g->visibility = attrs.visibility;
                g->alignment  = attrs.alignment;
            }
            return value;
        }

        // Its attributes are the declaration's, for the linker and for `@typeInfo`
        auto  value{TRY(comp::decls{a_.comp_}.declare_extern(a_.u_, decl, type))};
        auto& fn{*value.as<function_ref>().fn};
        if (!fn.sealed) { fn.attributes = TRY(attributes{a_}.decl_attributes(d, value)); }
        for (const auto gir_fn : a_.comp_.gir().get_functions()) {
            if (gir_fn->get_name() == fn.symbol && gir_fn->get_linkage() == gir::linkage::EXTERN) {
                gir_fn->set_attributes(*fn.attributes);
            }
        }
        return value;
    }

    const bool     comptime_mut{d.has(decl_flags::COMPTIME) && d.has(decl_flags::MUT)};
    constexpr auto STORAGE_FLAGS{HANDLED_FLAGS | decl_flags::EXPORT | decl_flags::THREADLOCAL};
    ASSERT((d.flags & ~STORAGE_FLAGS) == decl_flags::NONE && d.extern_target.len == 0,
           "the parser gives an `extern` declaration a type and no value");
    ASSERT(d.value_body, "the parser gives every declaration that isn't `extern` a value");
    if (comptime_mut) { return comptime_global(d, src); }

    stdx::option<types::type&> declared;
    // An immutable `Ctor(auto)` binding takes the instance its value turns out to be
    stdx::option<types::type&> pattern;
    bool                       infers{false};
    if (d.type_body) {
        auto& type{*TRY(a_.eval_type(a_.mod().body(d.type_body), src))};
        if (type.get_data().is<types::ctor_pattern>() && !d.has(decl_flags::MUT)) {
            pattern.emplace(type);
        } else {
            // A `const` may name a compile-time-only type, which it folds into its readers
            TRY(type_checks{a_}.check_unpolymorphic(type, src));
            if (type.get_kind() != types::type_kind::UNDEFINED || !d.has(decl_flags::CONSTANT)) {
                TRY(type_checks{a_}.check_storable(type, src));
            }
            infers = type.get_kind() == types::type_kind::AUTO;
            if (!infers) { declared.emplace(type); }
        }
    }

    // A `const` naming a `@[testing]` function is an alias, which keeps its restriction
    const auto value_body{a_.mod().body(d.value_body)};
    if (d.has(decl_flags::CONSTANT) && !value_body.empty() &&
        a_.mod().tag_of(value_body.back()) == tag::yield) {
        a_.aliased_ = as_inst(a_.mod().data_of(value_body.back()).un.operand);
    }
    auto value{a_.eval_comptime(value_body)};
    if (!value && value.error() == stop::RUNTIME) {
        return a_.comp_.report_runtime_need(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, std::string{GLOBAL_CONSTANT});
    }

    if (!value) { return stdx::err{value.error()}; }
    a_.note_break_origin(decl, value_body);
    if (pattern) { declared.emplace(*TRY(a_.bound_type(*pattern, *value, src))); }

    // `auto` takes its type from the value, which `undefined` doesn't have
    if (infers && a_.type_of(*value).get_kind() == types::type_kind::UNDEFINED) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::AUTO_WITHOUT_INITIALIZER,
                               "Type 'auto' requires an initializer expression");
    }
    if (const auto known{a_.comptime_value(*value)};
        known && a_.comp_.constants().is_type(*known) &&
        a_.comp_.constants().type_at(*known).get_kind() == types::type_kind::AUTO) {
        return a_.comp_.report(
            a_.u_, src, sema::error::ILLEGAL_AUTO_USAGE, "Type aliases cannot be 'auto'");
    }
    const auto attrs{TRY(attributes{a_}.decl_attributes(d, *value))};

    // A module alias has no storage
    if (value->is<module_ref>()) {
        if (declared) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                "A module has no type to annotate; write `const m = ...` without one");
        }
        return *value;
    }

    if (const auto set{value->as_opt<method_set>()}) {
        // Without a type to pick by it goes on naming all of them
        if (!declared) { return *value; }
        const auto pointee{types::pointee_of(*declared)};
        const auto signature{(pointee ? *pointee : *declared).get_data().as_opt<types::function>()};
        const method_sets sets{a_};
        if (!signature) { return sets.report_unpicked(*set, src); }
        value = result<operand>{TRY(sets.pick_as(*set, *signature, src))};
    }

    if (value->is<function_ref>() || value->is<generic_ref>()) {
        // An immutable one names the function, while a `let mut` keeps it in storage
        const auto fn{value->as_opt<function_ref>()};
        const bool is_mut{d.has(decl_flags::MUT)};
        if (!declared || (fn && !is_mut && callables{a_}.names_function(*fn, *declared))) {
            return *value;
        }

        // A typed `fn` or `^fn` global holds the function as a value
        const auto held{[&] {
            const auto scope{a_.comptime_scope()};
            return callables{a_}.as_erased_callable(*value, *declared, src);
        }()};
        const auto erased{TRY(held)};
        if (!erased) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("A function can't be stored as '{}'",
                                               a_.comp_.ctx().type_display_name(*declared)));
        }

        // A constant one is folded where it is read, with no storage
        if (!is_mut) { return *erased; }
        return analyze_global(decl, *erased, declared, attrs, src);
    }

    // A `let` global has storage, which `undefined` with no type to take can't fill
    if (!d.type_body && !d.has(decl_flags::CONSTANT)) {
        TRY(a_.reject_untyped_undefined(*value, src));
    }

    const bool needs_concrete{infers || (!d.type_body && d.has(decl_flags::MUT))};
    if (needs_concrete && types::is_comptime_numeric(a_.type_of(*value).get_kind())) {
        declared.emplace(a_.comp_.ctx().default_concrete(a_.type_of(*value)));
    }

    const auto global{analyze_global(decl, *value, declared, attrs, src)};
    if (!global && global.error() == stop::RUNTIME) {
        return a_.comp_.report_runtime_need(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, std::string{GLOBAL_CONSTANT});
    }

    return global;
}

auto decls::declares_type(const decl& d) const -> bool {
    const auto body{a_.mod().body(d.value_body)};
    if (body.empty() || a_.mod().tag_of(body.back()) != tag::yield) { return false; }
    const auto yielded{as_inst(a_.mod().data_of(body.back()).un.operand)};
    if (!yielded) { return false; }
    switch (a_.mod().tag_of(*yielded)) {
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl: return true;
    default:                  return false;
    }
}

auto decls::callable_init_type(const ip::value& init, types::type& type) -> types::type& {
    if (!types::is_erased_fn(type) && !types::is_fat_callable(type)) { return type; }
    const auto address{init.data.as_opt<ip::address_value>()};
    const auto text{init.data.as_opt<std::string>()};
    const auto symbol{address ? stdx::option<std::string_view>{address->symbol}
                      : text  ? stdx::option<std::string_view>{*text}
                              : stdx::none};
    if (!symbol) { return type; }
    const auto fn{a_.comp_.function_named(*symbol)};
    return fn ? *fn->type : type;
}

auto decls::analyze_global(decl_id                          decl,
                           const operand&                   value,
                           stdx::option<types::type&>       declared,
                           const sema::resolved_attributes& attrs,
                           const source&                    src) -> result<operand> {
    const auto& d{a_.mod().decl_at(decl)};
    const auto  constant_index{a_.comptime_value(value)};
    if (d.has(decl_flags::LET) || d.has(decl_flags::MUT)) {
        TRY(type_checks{a_}.reject_type_holding(declared ? *declared : a_.type_of(value), src));
    }

    // A module-level `comptime let mut` read as a value is what its memory holds now
    if (const auto memory{value.as_opt<comptime_place>()}; memory && !constant_index) {
        return analyze_global(decl, a_.load_comptime(*memory), declared, attrs, src);
    }

    if (!constant_index) {
        if (a_.is_untyped_literal(value)) {
            // An inferred cast or a range has a type of its own
            const auto init{value.as_opt<anon_init>()};
            const bool is_range{init && a_.mod().tag_of(init->inst) == tag::range};
            if (!declared && (value.is<cast_ref>() || is_range || a_.is_aggregate_literal(value))) {
                return analyze_global(decl, TRY(a_.concrete(value, src)), declared, attrs, src);
            }

            // A constant enum literal has no storage and takes its type where it is read
            const bool is_mut{d.has(decl_flags::LET) || d.has(decl_flags::MUT)};
            if (!declared && value.is<enum_literal>() && !is_mut) { return value; }
            if (!declared) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::TYPE_MISMATCH,
                    "A module-level declaration of an untyped value needs a type written");
            }

            return analyze_global(
                decl,
                TRY(a_.coerce_to(value, *declared, src, {.what = use_site::kind::STORE})),
                declared,
                attrs,
                src);
        }

        // What a global holds is fixed before the program runs
        return a_.comp_.report(
            a_.u_, src, sema::error::COMPTIME_EVALUATION_FAILED, std::string{GLOBAL_CONSTANT});
    }

    const auto& pool{a_.comp_.constants()};

    // An untyped type alias is listed by name, with no storage of its own
    if (pool.is_type(*constant_index)) {
        if (d.has(decl_flags::LET) || d.has(decl_flags::MUT)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::MUTABLE_TYPE_BINDING,
                                   std::string{messages::MUTABLE_TYPE_BINDING});
        }

        if (declared && declared->get_kind() != types::type_kind::TYPE) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_USED_AS_VALUE,
                fmt::format("'{}' is a type, not a value",
                            a_.comp_.ctx().type_display_name(pool.type_at(*constant_index))));
        }

        // Only a module-level alias is listed and never one of `type` itself
        const bool module_level{std::ranges::contains(a_.mod().root_namespace().decls, decl)};
        const bool of_type{pool.type_at(*constant_index).get_kind() == types::type_kind::TYPE};
        if (!declared && !declares_type(d) && module_level && !of_type &&
            !a_.comp_.is_prelude(a_.u_)) {
            a_.comp_.gir().add_type(std::string{a_.mod().string(d.name)},
                                    pool.type_at(*constant_index));
        }

        return value;
    }

    // An `undefined` that isn't given a storable type has nothing to store
    const bool undefined_type{!declared || declared->get_kind() == types::type_kind::UNDEFINED};
    if (undefined_type && a_.type_of(value).get_kind() == types::type_kind::UNDEFINED) {
        return value;
    }
    const auto coerced{
        declared ? TRY(a_.coerce_to(value, *declared, src, {.what = use_site::kind::STORE}))
                 : value};

    // Heap memory it holds becomes read-only globals, which outlast the compilation
    const auto  index{TRY(a_.freeze_heap(*a_.comptime_value(coerced), src))};
    auto        stored{index == *a_.comptime_value(coerced) ? coerced : operand{index}};
    auto&       type{declared ? *declared : a_.type_of(stored)};
    const bool  is_mutable{d.has(decl_flags::MUT)};
    const auto& data{pool.value_at(index).data};
    TRY(a_.reject_escaping_memory(index, src));
    // A `mut` field is written at runtime, so its global is storage and never a folded value
    const bool live{TRY(a_.comp_.holds_mutable_field(a_.u_, src, type))};
    if (live && !is_mutable && !d.has(decl_flags::LET)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::CONST_HOLDS_MUTABLE_FIELD,
                               fmt::format("A `const` can't be a '{}', which holds a `mut` field "
                                           "and so changes at runtime; declare it `let`",
                                           a_.comp_.ctx().type_display_name(type)));
    }

    // A compile-time frame stays a compile-time value, which runtime code can't read
    if (comp::frames{a_.comp_}.holds_comptime_frame(index)) {
        if (d.has(decl_flags::CONSTANT) && !d.has(decl_flags::EXPORT)) { return stored; }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_FRAME_ESCAPES,
            "A global can't hold a generator or future made at compile time, which "
            "has no storage at runtime");
    }

    // An address of a module-level `comptime let mut` is only a name for compile-time code
    if (holds_memory(pool, index)) {
        if (d.has(decl_flags::CONSTANT) && !d.has(decl_flags::EXPORT)) { return stored; }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_MUT_ADDRESS_OF,
            "A global can't hold an address of compile-time memory, which has no "
            "storage at runtime");
    }

    // An aggregate has no operand form, so the global holds it apart
    const bool is_aggregate{data.is<ip::aggregate_value>() || data.is<ip::union_value>()};
    if (is_aggregate && !is_mutable &&
        (holds_types(type) || types::only_at_comptime(type) ||
         type.get_kind() == types::type_kind::SLICE)) {
        return stored;
    }

    // A ctor instance's constant is folded wherever it is read, but its `let` has an address
    const bool instance_let{a_.scope_ && a_.scope_->in_call && d.has(decl_flags::LET)};
    if (a_.scope_ && a_.scope_->in_call && !is_mutable && !instance_let) { return stored; }
    // An `undefined` written as the initializer leaves the global unset, one it computes is kept
    const auto init_body{a_.mod().body(d.value_body)};
    const bool written_undefined{
        !init_body.empty() && a_.mod().tag_of(init_body.back()) == tag::yield &&
        as_well_known(a_.mod().data_of(init_body.back()).un.operand) == well_known::undefined};
    const bool is_undefined{data.is<ip::undefined_value>() && written_undefined};
    if (is_undefined && is_mutable && TRY(comp::drops{a_.comp_}.needed(type))) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::UNDROPPABLE_FIELD,
            fmt::format("Assigning this global drops the '{}' it holds, which `undefined` isn't; "
                        "make it an `Option` that starts as `.none`",
                        a_.comp_.ctx().type_display_name(type)));
    }
    const bool text_array{data.is<std::string>() && type.get_kind() == types::type_kind::ARRAY};
    auto&      init_type{callable_init_type(pool.value_at(index), type)};
    auto       symbol_name{TRY(a_.global_symbol(decl, src))};
    auto&      global{a_.comp_.gir().add_global(
        std::move(symbol_name),
        type,
        !is_mutable && !live,
        is_undefined || is_aggregate ? stdx::none
                                     : stdx::option<gir::value>{a_.constant(index, init_type)},
        comp::decls::linkage_of(d))};
    if (is_aggregate) { global.const_init.emplace(index); }
    if (d.link_name.len != 0) { global.link_name = std::string{a_.mod().string(d.link_name)}; }
    global.is_thread_local = d.has(decl_flags::THREADLOCAL);
    global.is_weak         = d.has(decl_flags::WEAK);
    global.visibility      = attrs.visibility;
    global.alignment       = attrs.alignment;
    a_.comp_.note_storage(a_.u_, decl);
    if (a_.comp_.is_root(a_.u_)) { a_.comp_.note_root_global(global.name); }
    // A string array is read where the global stores it, a volatile one at each read
    const bool is_volatile{type.is_volatile()};
    if (!is_mutable && !is_aggregate && !text_array && !is_volatile && !instance_let && !live) {
        return stored;
    }
    const auto symbol{a_.comp_.lasting_name(global.name)};
    if (live && !is_mutable) {
        return global_ref{.symbol = symbol, .type = &type, .is_mutable = false};
    }
    if (!is_mutable && !is_volatile) {
        return global_const{.symbol = symbol, .type = &type, .value = index};
    }
    return global_ref{symbol, &type};
}

auto decls::declare_extern_global(decl_id decl, types::type& type, const source& src)
    -> result<operand> {
    const auto&       d{a_.mod().decl_at(decl)};
    const std::string name{a_.mod().string(d.name)};
    const auto target{d.extern_target.len != 0 ? std::string{a_.mod().string(d.extern_target)}
                                               : std::string{"c"}};

    // An `extern let` that holds a `mut` field is used where it lives, as one defined here is
    const bool is_mutable{d.has(decl_flags::MUT)};
    const bool live{TRY(a_.comp_.holds_mutable_field(a_.u_, src, type))};
    const auto reached{[&](std::string_view symbol) {
        return global_ref{.symbol = symbol, .type = &type, .is_mutable = is_mutable || !live};
    }};

    // Modules declaring the same extern global share one declaration
    if (const auto existing{a_.comp_.global_named(name)};
        existing && existing->name == name && existing->linkage == gir::linkage::EXTERN) {
        a_.comp_.note_storage(a_.u_, decl);
        return reached(a_.comp_.lasting_name(existing->name));
    }

    auto& global{a_.comp_.gir().add_global(
        name, type, !is_mutable && !live, stdx::none, gir::linkage::EXTERN, target)};
    global.link_name = d.link_name.len != 0 ? std::string{a_.mod().string(d.link_name)} : name;
    global.is_thread_local = d.has(decl_flags::THREADLOCAL);
    global.is_weak         = d.has(decl_flags::WEAK);
    a_.comp_.note_storage(a_.u_, decl);

    // Its value is the linker's, so every read loads it
    return reached(a_.comp_.lasting_name(global.name));
}

} // namespace ghoti::sema::analysis
