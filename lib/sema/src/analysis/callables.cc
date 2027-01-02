#include "callables.hh"

#include <algorithm>
#include <stdx/utility.hh>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "arguments.hh"
#include "ast/attributes.hh"
#include "ast/id.hh"
#include "bounds.hh"
#include "calls.hh"
#include "default_args.hh"
#include "entry.hh"
#include "generics.hh"
#include "gir/const_value.hh"
#include "gir/instruction.hh"
#include "gsl/pointers"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

constexpr u64 CLOSURE_MARKER{0x7569725f636c6f73};
constexpr u64 GENERIC_VALUE_MARKER{0x7569725f67656e76};

// Whether the closure borrows a place or mutates its own copy in comptime memory
[[nodiscard]] auto captures_place(const module_t& m, inst_id closure) -> bool {
    record_reader rec{m, m.data_of(closure).pl.extra};
    rec.skip_ref();
    const auto count{rec.count()};
    bool       any{false};
    for (u32 i{0}; i < count; ++i) {
        rec.skip_ref();
        const auto bits{rec.u32_field()};
        any = any ||
              (bits & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED | flags::CAPTURE_OWNED)) != 0;
        rec.skip_str();
    }

    return any;
}

// The methods each receiver-only capture is called with, by its slot
[[nodiscard]] auto receiver_methods(const module_t& m, inst_id closure)
    -> std::vector<std::pair<u32, std::string_view>> {
    record_reader rec{m, m.data_of(closure).pl.extra};
    rec.skip_ref();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    std::vector<std::pair<u32, std::string_view>> methods;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto slot{rec.u32_field()};
        methods.emplace_back(slot, rec.str_field());
    }
    return methods;
}

} // namespace

auto compilation::defer_body(instance& fn) -> void {
    if (queue_.empty() || queue_.back() != &fn) { return; }
    fn.queued = false;
    queue_.pop_back();
}

auto compilation::local_function_of(const unit&                    u,
                                    inst_id                        inst,
                                    gsl::not_null<const instance*> enclosing,
                                    gsl::span<const ip::index> captures) -> stdx::option<operand> {
    for (const auto& known : local_fns_) {
        if (known.unit_index == u.index && known.inst == inst && known.enclosing == enclosing &&
            std::ranges::equal(known.captures, captures)) {
            // Each probe analyzes the bodies it reaches, as what an earlier one found is gone
            const auto item{known.fn.as_opt<function_ref>()};
            if (item && probing()) { request_body(*item->fn); }
            return known.fn;
        }
    }

    return stdx::none;
}

auto compilation::declare_local(const unit& u, const instance& enclosing, local_decl decl)
    -> result<operand> {
    const bool  is_closure{!decl.env_captures.empty()};
    const bool  generic{comp::generics{*this}.is_generic(u, decl.func)};
    const auto& src{u.uir->src_of(decl.func)};
    // A generic is named for its binding, which its instances' symbols start with
    const auto        id{local_count_++};
    const std::string symbol{generic      ? std::string{decl.name}
                             : is_closure ? fmt::format("closure{}", id)
                                          : fmt::format("localfn.{}", id)};
    decl.member.symbol = lasting_name(symbol);
    auto declared{TRY(declare_function(u, enclosing.decl, decl.func, decl.member))};

    // A local function's body is emitted once a runtime use needs it
    if (const auto fn{declared.as_opt<function_ref>()}) {
        fn->fn->local_name  = decl.name;
        fn->fn->is_literal  = true;
        fn->fn->known_packs = decl.known_packs;
        defer_body(*fn->fn);
    }

    // A generic's or a ctor instance's function declares its own local generics, named apart
    const auto owner{enclosing.scope       ? stdx::option<nominal&>{*enclosing.scope}
                     : enclosing.self_type ? nominal_of(*enclosing.self_type)
                                           : stdx::none};
    const bool in_ctor{owner && owner->in_call};
    if (const auto g{declared.as_opt<generic_ref>()};
        g && (!enclosing.bindings.empty() || in_ctor)) {
        g->fn->suffix = fmt::format("_i{:016x}", id);
        if (in_ctor) {
            g->fn->suffix += fmt::format("_in_{}", comp::generics{*this}.mangle_type(*owner->type));
        }
    }

    local_fns_.emplace_back<local_fn>({
        .unit_index = u.index,
        .inst       = decl.inst,
        .enclosing  = &enclosing,
        .captures   = decl.member.captures,
        .fn         = declared,
    });
    if (!is_closure) {
        // A generic that names itself reads its name as the generic in each instance
        if (const auto g{declared.as_opt<generic_ref>()}) { g->fn->self_capture = decl.self_slot; }
        if (const auto fn{declared.as_opt<function_ref>()}) {
            fn->fn->self_capture = decl.self_slot;
        }
        return declared;
    }

    // The environment is a type of its own, which the body takes by `&mut` first
    const types::key_t key{
        types::type_kind::CLOSURE, types::mut::CONSTANT, CLOSURE_MARKER, ctx_.declared_types++};
    auto&      env_type{*ctx_.pool[key]};
    const auto captures{
        make_uninit_span<types::closure_capture>(ctx_.arena, decl.env_captures.size())};
    std::ranges::copy(decl.env_captures, captures.begin());
    auto& env{*arena_.make<closure_env>(closure_env{
        .type       = &env_type,
        .fields     = std::move(decl.fields),
        .pack_slots = std::move(decl.pack_slots),
        .self_name  = generic ? "env" : "self",
        .self_slot  = decl.self_slot,
        .id         = id,
    })};

    // A generic's binding holds the environment under a function type of the generic's own
    if (const auto g{declared.as_opt<generic_ref>()}) {
        ASSERT(decl.signature, "AstGen gives a local generic's binding its signature");
        auto& signature{*decl.signature};
        env_type.resolve<types::closure_t>(captures, signature, signature);
        auto& value_type{new_generic_value(*g->fn, signature)};
        value_type.set_generic_env(env_type);
        env.value_type.emplace(value_type);
        g->fn->env.emplace(env);
        closure_generics_.emplace(&env_type, g->fn);
        return declared;
    }

    auto& fn{*declared.as<function_ref>().fn};
    auto& signature{*fn.type};
    auto& impl{with_environment(signature, env_type)};
    env_type.resolve<types::closure_t>(captures, signature, impl);
    fn.type = &impl;
    fn.env.emplace(env);
    closure_bodies_.emplace(&env_type, &fn);

    // An inferred return is the body's, so the body is analyzed now and the type rebuilt with it
    if (fn.infers_return) {
        TRY(infer_return(fn, u, src));
        const auto params{ctx_.pool.get_many_unsafe(fn.params.size())};
        for (usize i{0}; i < fn.params.size(); ++i) { params[i] = fn.params[i]; }
        const auto& sig{signature.get_data().as<types::function>()};
        auto&       inferred{
            ctx_.get_function(params, *fn.return_type, sig.is_variadic, sig.conv, false)};
        env_type.resolve<types::closure_t>(captures, inferred, *fn.type);
    }
    return declared;
}

auto compilation::new_generic_value(generic_fn& g, types::type& signature) -> types::type& {
    const auto& sig{signature.get_data().as<types::function>()};
    const auto  id{local_count_++};
    auto&       value_type{*ctx_.pool[types::key_t{types::type_kind::FUNCTION,
                                                   types::mut::CONSTANT,
                                                   GENERIC_VALUE_MARKER,
                                                   ctx_.declared_types++}]};
    value_type.resolve<types::function>(sig.params, sig.return_type, false, false, sig.conv);
    value_type.mark_generic_value();
    if (g.sealed) {
        sealed_values_.insert_or_assign(&g, generic_value_entry{.type = &value_type, .id = id});
    } else {
        g.value_type.emplace(value_type);
        g.value_id = id;
    }
    closure_generics_.emplace(&value_type, &g);
    return value_type;
}

auto compilation::generic_value_type(generic_fn& g) -> result<gsl::not_null<types::type*>> {
    if (g.value_type) { return &*g.value_type; }
    if (const auto here{sealed_values_.find(&g)}; here != sealed_values_.end()) {
        return here->second.type;
    }
    analyzer   sig{*this, *g.owner};
    const auto signature{TRY(callables{sig}.local_generic_signature(g.func, {}))};
    return &new_generic_value(g, *signature);
}

auto compilation::generic_value(generic_fn& g) -> result<ip::index> {
    ASSERT(!g.env, "a capturing generic's value is its environment");
    auto& type{*TRY(generic_value_type(g))};
    return constants().intern(fmt::format("gfn.{}", value_id_of(g)), type);
}

auto compilation::known_generic(ip::index value) -> stdx::option<generic_fn&> {
    if (constants().is_type(value)) { return stdx::none; }
    const auto type{constants().value_at(value).type};
    if (!type || !type->is_generic_value()) { return stdx::none; }
    const auto g{closure_generic(*type)};
    if (!g || g->env) { return stdx::none; }
    return g;
}

auto compilation::with_environment(types::type& signature, types::type& env_type) -> types::type& {
    const auto& sig{signature.get_data().as<types::function>()};
    const auto  params{ctx_.pool.get_many_unsafe(sig.params.size() + 1)};
    params[0] = &ctx_.get_reference(types::mut::MUTABLE, env_type);
    for (usize i{0}; i < sig.params.size(); ++i) { params[i + 1] = sig.params[i]; }
    return ctx_.get_function(params, sig.return_type, sig.is_variadic, sig.conv, false);
}

auto compilation::gir_type(const instance& fn) -> result<gsl::not_null<types::type*>> {
    const auto sig{fn.type->get_data().as_opt<types::function>()};
    if (!sig || !comp::entry{*this}.tracks_caller(fn)) { return fn.type; }
    auto& location{*TRY(prelude_type("SourceLocation", *fn.owner, fn.owner->uir->src_of(fn.func)))};
    const auto params{ctx_.pool.get_many_unsafe(sig->params.size() + 1)};
    for (usize i{0}; i < sig->params.size(); ++i) { params[i] = sig->params[i]; }
    params[sig->params.size()] = &location;
    return &ctx_.get_function(params, sig->return_type, sig->is_variadic, sig->conv, sig->erased);
}

auto compilation::c_side(types::type& fn_type) -> types::type& {
    const auto sig{fn_type.get_data().as_opt<types::function>()};
    if (!sig || sig->conv != ast::calling_convention::AUTO) { return fn_type; }
    return ctx_.get_function(
        sig->params, sig->return_type, sig->is_variadic, ast::calling_convention::C, sig->erased);
}

auto compilation::comptime_function(const instance& fn, gsl::span<const named_capture> captures)
    -> result<ip::index> {
    return comptime_copy(fn, fn.captures, *fn.type, captures);
}

auto compilation::closure_function(const instance& body, ip::index env) -> result<ip::index> {
    ASSERT(body.env, "only a closure's body reads an environment");
    const auto& closure_env{*body.env};
    const auto& closure{closure_env.type->get_data().as<types::closure_t>()};
    const auto& held{constants().value_at(env).data.as<ip::aggregate_value>()};

    // Each stored capture is read back, through the reference a borrowed one holds
    auto                       captures{body.captures};
    std::vector<named_capture> named;
    for (usize slot{0}; slot < closure_env.fields.size(); ++slot) {
        const auto field{closure_env.fields[slot]};
        if (!field) { continue; }
        const auto element{held.elements[*field]};
        ASSERT(element, "a compile-time environment sets every capture");
        auto value{*element};
        if (closure.captures[*field].mode == types::capture_mode::REF) {
            const auto& address{constants().value_at(value).data.as<ip::address_value>()};
            value = address.pointee.front();
        }

        captures[slot] = value;
        named.emplace_back(named_capture{closure.captures[*field].name, value});
    }

    return comptime_copy(body, std::move(captures), closure.signature, named);
}

auto compilation::comptime_copy(const instance&                fn,
                                std::vector<ip::index>         captures,
                                types::type&                   type,
                                gsl::span<const named_capture> named) -> result<ip::index> {
    const auto&              u{*fn.owner};
    std::vector<std::string> parts;
    for (const auto& [name, value] : named) {
        parts.emplace_back(fmt::format("{}.{}", name, mangle_value(value)));
    }

    // Named by the function's own symbol, which tells one generic instance's body from another's
    std::ranges::sort(parts);
    auto symbol{fmt::format("closureconst.cl.{}.{}", fn.symbol, fmt::join(parts, "."))};

    if (!const_functions_.contains(symbol)) {
        // A copy holding compile-time memory only runs at compile time, where that memory lives
        const bool           holds{std::ranges::any_of(
            captures, [&](ip::index capture) { return holds_memory(constants(), capture); })};
        const member_context member{
            .captures      = std::move(captures),
            .pack_captures = fn.pack_captures,
            .self_capture  = fn.env ? fn.env->self_slot : fn.self_capture,
            .self_type     = fn.self_type,
            .scope         = fn.scope,
            .impl          = fn.impl,
            .bounds        = fn.bounds,
            .symbol        = lasting_name(symbol),
        };
        const auto declared{TRY(declare_function(u, fn.decl, fn.func, member))};
        const auto copy{declared.as_opt<function_ref>()};
        ASSERT(copy, "a function's copy under a new symbol is a function too");
        if (holds) { copy->fn->comptime_only = true; }
        if (holds && copy->fn->generator) { copy->fn->generator->only_comptime = true; }
        // A global may hold the copy, so its body is always emitted
        const_functions_.emplace(symbol, copy->fn);
    }

    return constants().intern(symbol, type);
}

auto compilation::named_function(const function_names& names, ip::index value)
    -> stdx::option<instance&> {
    if (constants().is_type(value)) { return stdx::none; }
    const auto& known{constants().value_at(value)};
    const auto  text{known.data.as_opt<std::string>()};
    if (!text) { return stdx::none; }

    // A string that happens to spell a function's symbol is still a string
    const auto kind{known.type.transform([](const types::type& t) { return t.get_kind(); })};
    if (kind != types::type_kind::FUNCTION && kind != types::type_kind::CLOSURE) {
        return stdx::none;
    }
    const auto found{names.find(*text)};
    if (found == names.end()) { return stdx::none; }
    return *found->second;
}

auto compilation::const_function(ip::index value) -> stdx::option<instance&> {
    if (const auto copy{named_function(const_functions_, value)}) { return copy; }
    return plain_function(value);
}

auto compilation::function_value(instance& fn) -> ip::index {
    plain_functions_.emplace(fn.symbol, &fn);
    request_body(fn);
    return constants().intern(fn.symbol, *fn.type);
}

auto compilation::plain_function(ip::index value) -> stdx::option<instance&> {
    return named_function(plain_functions_, value);
}

auto compilation::mangle_value(ip::index value) -> std::string {
    // A copy is spelled by what it was copied from
    if (const auto copy{named_function(const_functions_, value)}) {
        constexpr auto PREFIX_LEN{std::string_view{"closureconst."}.size()};
        return copy->symbol.substr(PREFIX_LEN);
    }

    // Compile-time memory lives only in this analysis, as does an instance taking it
    if (holds_memory(constants(), value)) {
        return fmt::format("mem{}", std::to_underlying(value));
    }
    return gir::const_value::from_interned(constants(), value).mangle();
}

auto compilation::declare_comptime_closure(const unit&                        u,
                                           const instance&                    enclosing,
                                           inst_id                            func,
                                           member_context                     member,
                                           std::vector<stdx::option<operand>> env,
                                           u32 frame) -> result<operand> {
    member.symbol = lasting_name(fmt::format("closure{}", local_count_++));
    auto declared{TRY(declare_function(u, enclosing.decl, func, member))};
    if (const auto fn{declared.as_opt<function_ref>()}) {
        defer_body(*fn->fn);
        fn->fn->comptime_env = std::move(env);
        fn->fn->env_frame    = frame;
        if (fn->fn->generator) { fn->fn->generator->only_comptime = true; }
    } else if (const auto g{declared.as_opt<generic_ref>()}) {
        g->fn->comptime_env = std::move(env);
        g->fn->env_frame    = frame;
    }

    return declared;
}

auto compilation::closure_body(const types::type& type) -> stdx::option<instance&> {
    const auto found{closure_bodies_.find(&type)};
    if (found == closure_bodies_.end()) { return stdx::none; }
    return *found->second;
}

auto compilation::closure_generic(const types::type& type) -> stdx::option<generic_fn&> {
    const auto found{closure_generics_.find(&type)};
    if (found == closure_generics_.end()) { return stdx::none; }
    return *found->second;
}

auto callables::wrapping_closure(inst_id func) const -> bool {
    // Only what reads the values the closure captures comes between the two
    const auto& m{a_.mod()};
    for (auto at{std::to_underlying(func) + 1}; at < m.instruction_count(); ++at) {
        const inst_id next{at};
        const auto    t{m.tag_of(next)};
        if (t == tag::closure) {
            record_reader rec{m, m.data_of(next).pl.extra};
            return as_inst(*rec.ref_field()) == func;
        }

        if (t != tag::load && t != tag::capture && t != tag::own_type) { return false; }
    }

    return false;
}

auto callables::binder_of(inst_id value) const -> stdx::option<inst_id> {
    // A binding is numbered before its initializer, so any instruction may be the one
    const auto& m{a_.mod()};
    for (u32 at{0}; at < m.instruction_count(); ++at) {
        const inst_id next{at};
        const auto    t{m.tag_of(next)};
        if (t != tag::let_value && t != tag::const_local) { continue; }
        record_reader rec{m, m.data_of(next).pl.extra};
        rec.skip_str();
        DISCARD(rec.ref_field());
        if (t == tag::let_value) {
            if (as_inst(*rec.ref_field()) == value) { return next; }
            continue;
        }

        const auto body{rec.body_field()};
        if (!body.empty() && m.tag_of(body.back()) == tag::yield &&
            as_inst(m.data_of(body.back()).un.operand) == value) {
            return next;
        }
    }

    return stdx::none;
}

auto callables::binding_name_of(inst_id value) const -> std::string_view {
    const auto binder{binder_of(value)};
    if (!binder) { return "anonymous"; }
    record_reader rec{a_.mod(), a_.mod().data_of(*binder).pl.extra};
    return rec.str_field();
}

auto callables::local_generic_signature(inst_id func, gsl::span<const ref> captured)
    -> result<gsl::not_null<types::type*>> {
    // A type the enclosing body knows is that type, one a call binds stays `auto`
    const auto& m{a_.mod()};
    auto        rec{a_.record(func)};
    const auto  params{params_of(m, rec.body_field())};
    const auto  ret{rec.body_field()};
    auto&       auto_type{a_.builtin(types::type_kind::AUTO)};
    const auto  written{[&](gsl::span<const inst_id> body) -> result<gsl::not_null<types::type*>> {
        if (body.empty() || m.tag_of(body.back()) != tag::yield) { return &auto_type; }
        const auto  yielded{m.data_of(body.back()).un.operand};
        const auto& at{a_.src_of(body.back())};
        if (body.size() > 2) { return &auto_type; }
        const auto named{as_inst(yielded)};
        if (!named) { return a_.resolve_type(yielded, at); }

        // A type one of the literal's own parameters names is that parameter's `type`
        if (std::ranges::contains(params, *named)) { return &a_.builtin(types::type_kind::TYPE); }
        if (m.tag_of(*named) != tag::capture) { return &auto_type; }
        const auto slot{m.data_of(*named).un.aux};
        if (slot >= captured.size()) { return &auto_type; }
        const auto value{a_.comptime_value(TRY(a_.resolve(captured[slot], at)))};
        if (!value || !a_.comp_.constants().is_type(*value)) { return &auto_type; }
        return &a_.comp_.constants().type_at(*value);
    }};

    auto&      ctx{a_.comp_.ctx()};
    const auto types{ctx.pool.get_many_unsafe(params.size())};
    for (usize i{0}; i < params.size(); ++i) {
        record_reader p{a_.record(params[i])};
        p.skip_str();
        types[i] = TRY(written(p.body_field()));
    }

    auto& return_type{*TRY(written(ret))};
    return &ctx.get_function(types, return_type, false, conv_of(m, func), false);
}

auto callables::names_itself(stdx::option<inst_id> from) const -> bool {
    if (!from || a_.values_.contains(*from)) { return false; }
    const auto t{a_.mod().tag_of(*from)};
    return t == tag::let_value || t == tag::const_local;
}

auto callables::local_function(inst_id                                             func,
                               std::vector<ip::index>                              captures,
                               stdx::option<u32>                                   self_slot,
                               std::vector<std::pair<u32, std::vector<ip::index>>> known_packs,
                               std::vector<u32> pack_captures) -> result<operand> {
    if (const auto known{a_.comp_.local_function_of(a_.u_, func, a_.fn_.get(), captures)}) {
        return *known;
    }

    auto member{a_.member_context_here()};
    member.captures      = std::move(captures);
    member.pack_captures = std::move(pack_captures);
    return a_.comp_.declare_local(a_.u_,
                                  *a_.fn_,
                                  {.inst        = func,
                                   .func        = func,
                                   .member      = std::move(member),
                                   .name        = binding_name_of(func),
                                   .self_slot   = self_slot,
                                   .known_packs = std::move(known_packs)});
}

auto callables::comptime_closure(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    if (a_.comp_.speculating()) { return a_.comp_.needs_runtime(a_.u_, src); }
    record_reader rec{a_.record(inst)};
    const auto    func{*as_inst(*rec.ref_field())};
    const auto    count{rec.count()};

    // Every capture is known, or a place of compile-time memory the body borrows
    std::vector<ip::index>             known;
    std::vector<stdx::option<operand>> env;
    bool                               borrows{false};
    for (u32 i{0}; i < count; ++i) {
        const auto value_ref{*rec.ref_field()};
        const auto bits{rec.u32_field()};
        const bool by_ref{(bits & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED)) != 0};
        const bool owned{(bits & flags::CAPTURE_OWNED) != 0};
        rec.skip_str();
        if (names_itself(as_inst(value_ref))) { return a_.comp_.needs_runtime(a_.u_, src); }

        // A copy of its own captures a read of a `let mut`, whose memory it copies
        auto read{value_ref};
        if (const auto from{as_inst(value_ref)};
            owned && from && a_.mod().tag_of(*from) == tag::load) {
            read = a_.mod().data_of(*from).un.operand;
        }

        const auto target{TRY(a_.resolve(read, src))};
        const auto at{target.as_opt<comptime_place>()};
        if ((bits & flags::CAPTURE_BY_REF) != 0 && !at) {
            return a_.comp_.needs_runtime(a_.u_, src);
        }

        // A copy of its own is kept in memory its calls write
        if (owned) {
            const auto held{at ? a_.comptime_value(a_.load_comptime(*at))
                               : a_.comptime_value(target)};
            if (!held) { return a_.comp_.needs_runtime(a_.u_, src); }
            auto& type{a_.type_of(at ? a_.load_comptime(*at) : target)};
            env.emplace_back(operand{a_.comp_.new_alloc({
                .type                = type,
                .contents            = {.whole = *held, .parts = {}},
                .frame               = a_.frame_,
                .runtime_depth       = a_.absolute_runtime_depth(),
                .keeps_comptime_type = false,
            })});
            known.emplace_back(capture_placeholder(type));
            borrows = true;
            continue;
        }

        if (by_ref && at) {
            env.emplace_back(target);
            known.emplace_back(capture_placeholder(a_.type_of(a_.load_comptime(*at))));
            borrows = true;
            continue;
        }

        const auto index{a_.comptime_value(at ? a_.load_comptime(*at) : target)};
        if (!index) { return a_.comp_.needs_runtime(a_.u_, src); }
        env.emplace_back(stdx::none);
        known.emplace_back(*index);
    }

    // A closure over known values is its environment, as a runtime one is
    if (!borrows) {
        if (a_.fn_) { return closure_value(inst); }
        return local_function(func, std::move(known));
    }
    auto member{a_.member_context_here()};
    member.captures = std::move(known);
    member.pack_captures.clear();
    return a_.comp_.declare_comptime_closure(
        a_.u_, *a_.fn_, func, std::move(member), std::move(env), a_.frame_);
}

auto callables::known_capture(const operand& value) -> result<stdx::option<ip::index>> {
    if (const auto index{a_.comptime_value(value)}) { return index; }

    // A module is captured as the type its name has, which reading the capture turns back
    if (const auto m{value.as_opt<module_ref>()}) {
        auto& named{a_.comp_.ctx().get_module(*m->target->source)};
        return stdx::option<ip::index>{analyzer::interned_type(named)};
    }

    // A local function is captured as its value, which a call goes through
    if (const auto fn{value.as_opt<function_ref>()}) {
        return stdx::option<ip::index>{a_.comp_.function_value(*fn->fn)};
    }
    if (const auto g{value.as_opt<generic_ref>()}; g && !g->fn->env) {
        return stdx::option<ip::index>{TRY(a_.comp_.generic_value(*g->fn))};
    }
    return stdx::option<ip::index>{};
}

auto callables::local_closure(inst_id inst) -> result<operand> {
    // One with no body is the function type it spells, which captures nothing
    record_reader rec{a_.record(inst)};
    const auto    func{*as_inst(*rec.ref_field())};
    if (is_bodyless(a_.mod(), func)) { return function_type(inst); }

    // A closure borrowing compile-time memory runs only there, as does one with no body around it
    if (!a_.fn_ || (a_.is_comptime() && captures_place(a_.mod(), inst))) {
        return comptime_closure(inst);
    }
    return closure_value(inst);
}

auto callables::runtime_type(ref value) -> stdx::option<types::type&> {
    const auto inst{as_inst(value)};
    const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
    if (held == a_.values_.end()) { return stdx::none; }
    const auto& op{held->second};
    if (!op.is<place>() && !op.is<slot_value>() && !op.is<gir::value>()) { return stdx::none; }
    return a_.type_of(op);
}

auto callables::function_type(inst_id inst) -> result<operand> {
    const auto&   src{a_.src_of(inst)};
    record_reader rec{a_.record(inst)};
    const auto    func{*as_inst(*rec.ref_field())};
    const auto    count{rec.count()};

    auto member{a_.member_context_here()};
    member.captures.clear();
    member.pack_captures.clear();
    for (u32 i{0}; i < count; ++i) {
        const auto value{*rec.ref_field()};
        rec.skip_u32().skip_str();
        // The type may ask what a runtime value's type is, but never what it holds
        if (const auto runtime{runtime_type(value)}) {
            member.captures.emplace_back(capture_placeholder(*runtime));
            continue;
        }

        const auto read{TRY(a_.resolve_value(value, src))};
        if (const auto pack{read.as_opt<pack_ref>()}) {
            std::vector<ip::index> elements;
            for (const auto& element : a_.packs_[pack->index]) {
                elements.emplace_back(capture_placeholder(a_.type_of(element)));
            }
            member.captures.emplace_back(pack_placeholder(elements));
            member.pack_captures.emplace_back(i);
            continue;
        }
        const auto index{TRY(known_capture(read))};
        member.captures.emplace_back(index ? *index : capture_placeholder(a_.type_of(read)));
    }
    return a_.comp_.declare_function(a_.u_, a_.fn_->decl, func, member);
}

auto callables::closure_value(inst_id inst) -> result<operand> {
    const auto&   src{a_.src_of(inst)};
    record_reader rec{a_.record(inst)};
    const auto    func{*as_inst(*rec.ref_field())};
    const auto    count{rec.count()};

    auto&                                               ctx{a_.comp_.ctx()};
    std::vector<ip::index>                              known;
    std::vector<stdx::option<u32>>                      fields;
    std::vector<types::closure_capture>                 captures;
    std::vector<gir::value>                             stored;
    stdx::option<u32>                                   self_slot;
    std::vector<named_capture>                          named;
    std::vector<ref>                                    capture_refs;
    std::vector<std::pair<u32, u32>>                    pack_slots;
    std::vector<std::pair<u32, std::vector<ip::index>>> known_packs;
    std::vector<std::pair<u32, ip::index>>              folded;
    std::vector<stdx::option<ip::index>>                env_values;
    std::vector<u32>                                    pack_captures;
    const auto                                          methods{receiver_methods(a_.mod(), inst)};

    // A receiver is borrowed only when a method called on it writes through `&mut self`
    const auto writes_through{[&](types::type& object, u32 slot) -> result<bool> {
        auto& owner{types::pointee_of(object) ? *types::pointee_of(object) : object};
        for (const auto& [at, method] : methods) {
            if (at != slot) { continue; }
            if (method.empty()) { return true; }
            const auto before{a_.comp_.speculate()};
            const auto member{bounds{a_}.member_of(owner, method, src)};
            a_.comp_.abandon(before);
            if (!member) { return true; }
            // Which of several impls' methods it calls isn't known yet
            if (const auto set{member->as_opt<method_set>()}) {
                if (TRY(method_sets{a_}.writes_receiver(*set, src))) { return true; }
                continue;
            }
            stdx::option<ast::type_modifier::modifier> how;
            if (const auto fn{member->as_opt<function_ref>()}) {
                how = fn->fn->self_modifier;
            } else if (const auto g{member->as_opt<generic_ref>()}) {
                how = a_.self_modifier_of(*g->fn->owner, g->fn->func);
            }
            const ast::type_modifier self{how.value_or(ast::type_modifier::modifier::VALUE)};
            if (self.is_mutable_ref() || self.is_mutable_ptr() || self.is_poly()) { return true; }
        }
        return false;
    }};
    const auto pack_error{[&](std::string_view name) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_CLOSURE_CAPTURE,
            fmt::format("A pack has no single place to share; list '{0}' or 'mut "
                        "{0}' to copy its values",
                        name));
    }};
    for (u32 i{0}; i < count; ++i) {
        const auto value_ref{*rec.ref_field()};
        capture_refs.emplace_back(value_ref);
        const auto bits{rec.u32_field()};
        const bool by_ref{(bits & flags::CAPTURE_BY_REF) != 0};
        const bool shared{(bits & flags::CAPTURE_SHARED) != 0};
        const bool owned{(bits & flags::CAPTURE_OWNED) != 0};
        const bool listed_copy{(bits & flags::CAPTURE_EXPLICIT) != 0 && !by_ref && !shared &&
                               !owned};
        const auto name{a_.comp_.lasting_name(rec.str_field())};
        const auto from{as_inst(value_ref)};
        // The literal's own binding, which a generic calls itself through
        if (names_itself(from)) {
            self_slot.emplace(i);
            fields.emplace_back(stdx::none);
            known.emplace_back(capture_placeholder(a_.builtin(types::type_kind::VOID_)));
            continue;
        }

        // A borrowed place is the variable, or an enclosing closure's copy it may change
        if (by_ref) {
            const auto target{TRY(a_.resolve(value_ref, src))};
            if (target.is<pack_ref>()) { return pack_error(name); }
            // A `comptime let mut` has no runtime place for a function to write through
            if (target.is<comptime_place>()) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                                       fmt::format("A function can't write the `comptime let mut` "
                                                   "'{}', which only compile-time code can change",
                                                   name));
            }
            stdx::option<gir::value>   address;
            stdx::option<types::type&> held;
            if (const auto at{target.as_opt<place>()}; at && at->is_mutable && !at->pending) {
                address.emplace(at->address);
                held.emplace(*at->pointee);
            } else if (const auto slot{target.as_opt<slot_value>()}; slot && slot->is_mutable) {
                address.emplace(slot->address);
                held.emplace(*slot->type);
            }
            // The enclosing closure's `mut` copy of a function is the function, held nowhere
            if (!address || !held) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::ILLEGAL_CLOSURE_CAPTURE,
                    fmt::format("'{}' is known at compile time, so there is no copy of it for a "
                                "closure to change",
                                name));
            }
            auto& captured{*held};

            // Called on only with methods that read it, it's a copy read where it's stored
            if ((bits & flags::CAPTURE_RECEIVER) != 0 && !TRY(writes_through(captured, i))) {
                stored.emplace_back(
                    gir::value{a_.builder_.emit_load(gir::value{address->data, captured}, captured),
                               captured});
                fields.emplace_back(static_cast<u32>(captures.size()));
                captures.emplace_back(types::closure_capture{
                    name, &captured, &captured, types::capture_mode::VALUE, true});
                known.emplace_back(capture_placeholder(captured));
                continue;
            }

            auto& storage{ctx.get_reference(types::mut::MUTABLE, captured)};
            stored.emplace_back(gir::value{address->data, storage});
            fields.emplace_back(static_cast<u32>(captures.size()));
            captures.emplace_back(
                types::closure_capture{name, &captured, &storage, types::capture_mode::MUT_REF});
            known.emplace_back(capture_placeholder(captured));
            continue;
        }

        // At compile time a value that isn't a place can't change, so sharing it is a copy of it
        const auto shared_target{shared ? stdx::option<operand>{TRY(a_.resolve(value_ref, src))}
                                        : stdx::none};
        const bool copies_value{shared && a_.is_comptime() && !shared_target->is<place>() &&
                                !shared_target->is<slot_value>() &&
                                !shared_target->is<pack_ref>() &&
                                !shared_target->is<comptime_place>()};

        // A shared capture borrows the original read-only, so the body sees later writes to it
        if (shared && !copies_value) {
            const auto& target{*shared_target};
            if (target.is<pack_ref>()) { return pack_error(name); }
            if (target.is<comptime_place>()) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                                       fmt::format("A function can't share the `comptime let mut` "
                                                   "'{0}' at runtime; list '{0}' to copy its value",
                                                   name));
            }
            stdx::option<gir::value>   address;
            stdx::option<types::type&> held;
            if (const auto at{target.as_opt<place>()}) {
                address.emplace(at->address);
                held.emplace(*at->pointee);
            } else if (const auto slot{target.as_opt<slot_value>()}) {
                address.emplace(slot->address);
                held.emplace(*slot->type);
            } else {
                const auto value{TRY(a_.resolve_value(value_ref, src))};
                const auto typed{TRY(a_.concrete(value, src))};
                held.emplace(a_.type_of(typed));
                address.emplace(a_.spill(TRY(a_.as_runtime(typed, src)), *held, false).address);
            }
            auto& captured{*held};
            auto& storage{ctx.get_reference(types::mut::CONSTANT, captured)};
            stored.emplace_back(gir::value{address->data, storage});
            fields.emplace_back(static_cast<u32>(captures.size()));
            captures.emplace_back(
                types::closure_capture{name, &captured, &storage, types::capture_mode::REF});
            known.emplace_back(capture_placeholder(captured));
            continue;
        }

        // A `const`, a compile-time parameter, a type or a function cannot be stored
        const auto value{TRY(a_.resolve_value(value_ref, src))};

        // A pack is copied element by element, from the fields that follow its slot
        if (const auto pack{value.as_opt<pack_ref>()}) {
            if (a_.is_comptime()) { return a_.comp_.needs_runtime(a_.u_, src); }
            const auto elements{a_.packs_[pack->index]};

            // A pack only measured stores nothing, its elements known by type alone
            if ((bits & flags::CAPTURE_UNREAD) != 0 &&
                !comp::generics{a_.comp_}.is_generic(a_.u_, func)) {
                std::vector<ip::index> typed;
                for (const auto& element : elements) {
                    auto& type{a_.type_of(TRY(a_.concrete(element, src)))};
                    typed.emplace_back(a_.comp_.constants().intern(ip::undefined_value{}, type));
                }

                known.emplace_back(pack_placeholder(typed));
                pack_captures.emplace_back(i);
                known_packs.emplace_back(i, std::move(typed));
                fields.emplace_back(stdx::none);
                continue;
            }

            // An empty pack has nothing to store
            if (elements.empty()) {
                known.emplace_back(pack_placeholder({}));
                pack_captures.emplace_back(i);
                known_packs.emplace_back(i, std::vector<ip::index>{});
                fields.emplace_back(stdx::none);
                continue;
            }
            fields.emplace_back(static_cast<u32>(captures.size()));
            pack_slots.emplace_back(i, static_cast<u32>(elements.size()));
            std::vector<ip::index> stand_ins;
            for (usize k{0}; k < elements.size(); ++k) {
                const auto typed{TRY(a_.concrete(elements[k], src))};
                auto&      captured{a_.type_of(typed)};
                stored.emplace_back(TRY(a_.as_runtime(typed, src)));
                stored.back().type.emplace(captured);
                stand_ins.emplace_back(capture_placeholder(captured));
                captures.emplace_back(types::closure_capture{
                    a_.comp_.lasting_name(fmt::format("{}#{}", name, k)),
                    &captured,
                    &captured,
                    owned ? types::capture_mode::OWNED : types::capture_mode::VALUE});
            }

            known.emplace_back(pack_placeholder(stand_ins));
            pack_captures.emplace_back(i);
            continue;
        }

        const auto index{TRY(known_capture(value))};

        // A runtime parameter is stored, though a compile-time call knows its value
        const bool param{from && a_.mod().tag_of(*from) == tag::param};
        const bool stored_param{param && a_.is_comptime() && !a_.is_comptime_param(*from) &&
                                index && !a_.comp_.constants().is_type(*index) &&
                                !types::is_comptime_numeric(a_.type_of(value).get_kind())};
        const bool is_const{from && (a_.mod().tag_of(*from) == tag::const_local ||
                                     (param && index && !stored_param))};
        // A capturing generic's binding holds its environment, which is captured like a value
        const auto generic{value.is<slot_value>() ? a_.comp_.closure_generic(a_.type_of(value))
                                                  : stdx::none};
        const bool holds_env{generic && generic->env};
        const bool runtime{holds_env || (!is_const && !value.is<function_ref>() &&
                                         !value.is<generic_ref>() && !value.is<module_ref>() &&
                                         !(index && a_.comp_.constants().is_type(*index)))};
        if (!runtime) {
            ASSERT(index, "a capture that isn't stored is a known value");
            fields.emplace_back(stdx::none);
            known.emplace_back(*index);
            continue;
        }

        if (a_.is_comptime() && !index) { return a_.comp_.needs_runtime(a_.u_, src); }
        const auto typed{TRY(a_.concrete(value, src))};
        auto&      captured{a_.type_of(typed)};

        // At compile time the environment holds the known value, as the runtime one would
        if (a_.is_comptime()) {
            const auto held{a_.comptime_value(typed)};
            if (!held || captured.is_generic_value()) { return a_.comp_.needs_runtime(a_.u_, src); }
            // A shared value is held as a reference to it, which is what runtime's closure holds
            if (copies_value) {
                auto&      storage{ctx.get_reference(types::mut::CONSTANT, captured)};
                const auto address{a_.comp_.constants().intern(
                    ip::address_value{.symbol = {}, .pointee = {*held}}, storage)};
                named.emplace_back(named_capture{name, address});
                folded.emplace_back(i, address);
                env_values.emplace_back(address);
                fields.emplace_back(static_cast<u32>(captures.size()));
                captures.emplace_back(
                    types::closure_capture{name, &captured, &storage, types::capture_mode::REF});
                known.emplace_back(capture_placeholder(captured));
                continue;
            }
            named.emplace_back(named_capture{name, *held});
            folded.emplace_back(i, *held);
            env_values.emplace_back(*held);
            fields.emplace_back(static_cast<u32>(captures.size()));
            captures.emplace_back(types::closure_capture{name,
                                                         &captured,
                                                         &captured,
                                                         owned ? types::capture_mode::OWNED
                                                               : types::capture_mode::VALUE});
            known.emplace_back(capture_placeholder(captured));
            continue;
        }

        // A capturing generic is called through its environment, so it is borrowed unless listed
        if (captured.is_generic_value() && !owned && !listed_copy) {
            const auto slot{typed.as_opt<slot_value>()};
            ASSERT(slot, "a capturing generic's binding is a slot holding its environment");
            auto& storage{ctx.get_reference(types::mut::MUTABLE, captured)};
            stored.emplace_back(gir::value{slot->address.data, storage});
            fields.emplace_back(static_cast<u32>(captures.size()));
            captures.emplace_back(
                types::closure_capture{name, &captured, &storage, types::capture_mode::MUT_REF});
            known.emplace_back(capture_placeholder(captured));
            continue;
        }

        // A copy is held by value whatever its size, so a closure of copies can escape
        stored.emplace_back(TRY(a_.as_runtime(typed, src)));
        stored.back().type.emplace(captured);
        fields.emplace_back(static_cast<u32>(captures.size()));
        captures.emplace_back(types::closure_capture{name,
                                                     &captured,
                                                     &captured,
                                                     owned ? types::capture_mode::OWNED
                                                           : types::capture_mode::VALUE});
        known.emplace_back(capture_placeholder(captured));
    }

    if (a_.is_comptime() && !named.empty()) {
        if (self_slot) { return a_.comp_.needs_runtime(a_.u_, src); }

        // A generic's instances read the known captures it was declared with
        if (comp::generics{a_.comp_}.is_generic(a_.u_, func)) {
            for (const auto& [slot, value] : folded) { known[slot] = value; }
            auto plain{
                TRY(local_function(func, std::move(known), {}, {}, std::move(pack_captures)))};
            if (!plain.is<generic_ref>()) { return a_.comp_.needs_runtime(a_.u_, src); }
            return plain;
        }
    }

    if (captures.empty()) {
        return local_function(
            func, std::move(known), self_slot, std::move(known_packs), std::move(pack_captures));
    }
    if (a_.is_comptime() && named.empty()) { return a_.comp_.needs_runtime(a_.u_, src); }

    // A `const` names a compile-time value, which an environment of runtime values isn't, while a
    // generic's instances are each built where they are called
    if (const auto binder{binder_of(inst)}; !a_.is_comptime() && binder &&
                                            a_.mod().tag_of(*binder) == tag::const_local &&
                                            !comp::generics{a_.comp_}.is_generic(a_.u_, func)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_BINDING_KIND,
            fmt::format("A 'const' function cannot capture the runtime value '{}'; "
                        "declare the closure with 'let'",
                        captures.front().name));
    }

    auto declared{a_.comp_.local_function_of(a_.u_, inst, a_.fn_.get(), known)};
    if (!declared) {
        auto member{a_.member_context_here()};
        member.captures      = std::move(known);
        member.pack_captures = std::move(pack_captures);
        stdx::option<types::type&> signature;
        if (comp::generics{a_.comp_}.is_generic(a_.u_, func)) {
            signature.emplace(*TRY(local_generic_signature(func, capture_refs)));
        }

        declared.emplace(TRY(a_.comp_.declare_local(a_.u_,
                                                    *a_.fn_,
                                                    {.inst         = inst,
                                                     .func         = func,
                                                     .member       = std::move(member),
                                                     .name         = binding_name_of(inst),
                                                     .env_captures = std::move(captures),
                                                     .fields       = std::move(fields),
                                                     .pack_slots   = std::move(pack_slots),
                                                     .self_slot    = self_slot,
                                                     .known_packs  = std::move(known_packs),
                                                     .signature    = signature})));
    }

    const auto  generic{declared->as_opt<generic_ref>()};
    const auto& env{generic ? *generic->fn->env : *declared->as<function_ref>().fn->env};

    // A closure made at compile time is its known environment, of the type a runtime one has
    if (a_.is_comptime()) {
        return operand{a_.comp_.constants().intern(ip::aggregate_value{std::move(env_values)},
                                                   env.value_type.value_or(*env.type))};
    }
    return build_environment(env, stored);
}

auto callables::capture_placeholder(types::type& type) -> ip::index {
    return a_.comp_.constants().intern(ip::undefined_value{}, type);
}

auto callables::pack_placeholder(gsl::span<const ip::index> elements) -> ip::index {
    auto&                                    pool{a_.comp_.constants()};
    std::vector<stdx::option<ip::index>>     held;
    std::vector<gsl::not_null<types::type*>> types;
    for (const auto element : elements) {
        held.emplace_back(element);
        types.emplace_back(&a_.type_of(element));
    }
    return pool.intern(ip::aggregate_value{std::move(held)},
                       a_.comp_.ctx().get_tuple(types, false));
}

auto callables::build_environment(const closure_env& env, gsl::span<const gir::value> stored)
    -> gir::value {
    // The environment is built in a slot of its own and read whole
    auto&      env_type{*env.type};
    const auto slot{a_.builder_.emit_alloca(env_type)};
    for (usize i{0}; i < stored.size(); ++i) {
        auto&      storage{*stored[i].type};
        const auto field{a_.builder_.emit_get_element_ptr(
            gir::value{slot, env_type}, {a_.usize_constant(i)}, storage)};
        a_.builder_.emit_store(gir::value{field, storage}, stored[i]).is_initializer = true;
    }

    return gir::value{a_.builder_.emit_load(gir::value{slot, env_type}, env_type),
                      env.value_type.value_or(env_type)};
}

auto callables::bind_environment(const closure_env& env, const gir::value& self) -> void {
    // Every capture is read once up front
    const auto& closure{env.type->get_data().as<types::closure_t>()};
    a_.env_values_.assign(env.fields.size(), stdx::none);
    if (env.self_slot) {
        a_.env_values_[*env.self_slot] = slot_value{
            .address    = gir::value{self.data, *env.type},
            .type       = env.type,
            .is_mutable = true,
        };
    }

    // A pack's elements are read into a pack of the body's own
    for (const auto& [slot, len] : env.pack_slots) {
        std::vector<operand> elements;
        for (u32 k{0}; k < len; ++k) {
            const auto       field{*env.fields[slot] + k};
            auto&            storage{*closure.captures[field].storage_type};
            const auto       address{a_.builder_.emit_get_element_ptr(
                gir::value{self.data, *env.type}, {a_.usize_constant(field)}, storage)};
            const gir::value at{address, storage};
            if (closure.captures[field].mode == types::capture_mode::OWNED) {
                elements.emplace_back(
                    slot_value{.address = at, .type = &storage, .is_mutable = true});
            } else {
                elements.emplace_back(gir::value{a_.builder_.emit_load(at, storage), storage});
            }
        }

        a_.env_values_[slot] = pack_ref{static_cast<u32>(a_.packs_.size())};
        a_.packs_.emplace_back(std::move(elements));
    }

    for (usize slot{0}; slot < env.fields.size(); ++slot) {
        const auto field{env.fields[slot]};
        if (!field || std::ranges::contains(env.pack_slots, slot, &std::pair<u32, u32>::first)) {
            continue;
        }

        const auto& capture{closure.captures[*field]};
        auto&       storage{*capture.storage_type};
        auto&       captured{*capture.captured_type};
        const auto  address{a_.builder_.emit_get_element_ptr(
            gir::value{self.data, *env.type}, {a_.usize_constant(*field)}, storage)};

        // A closure owns these copies, so a write to one is still there on the next call
        if (capture.mode == types::capture_mode::OWNED) {
            a_.env_values_[slot] = slot_value{
                .address = gir::value{address, storage}, .type = &storage, .is_mutable = true};
            continue;
        }

        // A receiver kept as a copy is read through a load, where it's stored
        if (capture.as_place) {
            a_.env_values_[slot] = place{
                .address = gir::value{address, storage}, .pointee = &storage, .is_mutable = false};
            continue;
        }

        const auto loaded{a_.builder_.emit_load(gir::value{address, storage}, storage)};
        if (capture.mode == types::capture_mode::VALUE) {
            a_.env_values_[slot] = gir::value{loaded, storage};
            continue;
        }

        // A borrowed capture reads like an immutable binding, a mutated one is a place
        const gir::value target{loaded, captured};
        if (captured.is_generic_value()) {
            a_.env_values_[slot] =
                slot_value{.address = target, .type = &captured, .is_mutable = true};
        } else if (capture.mode == types::capture_mode::MUT_REF) {
            a_.env_values_[slot] =
                place{.address = target, .pointee = &captured, .is_mutable = true};
        } else {
            a_.env_values_[slot] = slot_value{.address = target, .type = &captured};
        }
    }
}

namespace {

// Whether `thin` erased is `wanted`, whose own qualifiers a `mut` slot adds and its value ignores
[[nodiscard]] auto erases_to(context& ctx, types::type& thin, const types::type& wanted) -> bool {
    const auto fn{wanted.get_data().as_opt<types::function>()};
    if (!fn) { return false; }
    const auto& plain{
        ctx.get_function(fn->params, fn->return_type, fn->is_variadic, fn->conv, fn->erased)};
    return &ctx.with_erasure(thin, true) == &plain;
}

} // namespace

auto callables::names_function(const function_ref& fn, types::type& declared) -> bool {
    auto& thin{*fn.fn->type};
    return &declared == &thin || erases_to(a_.comp_.ctx(), thin, declared);
}

auto callables::require_runtime_body(const instance& body, const source& src) -> result<void> {
    TRY(where{a_}.require_met(body, src));
    // A return type that only exists at compile time is out of reach of a runtime environment
    if (!body.comptime_only) { return {}; }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::COMPTIME_EVALUATION_FAILED,
        fmt::format(
            "A closure returning '{}' must run at compile time, so it can't capture runtime values",
            a_.comp_.ctx().type_display_name(*body.return_type)));
}

auto callables::call_thunk(instance& body, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.require_runtime(src));
    const auto&          impl{body.type->get_data().as<types::function>()};
    const argument_count takes{
        .least = impl.params.size(), .most = impl.params.size(), .open = impl.is_variadic};
    if (!takes.takes(args.size())) {
        return a_.comp_.report(
            a_.u_, src, sema::error::ARITY_MISMATCH, wrong_count(takes, args.size()));
    }

    TRY(require_runtime_body(body, src));
    std::vector<gir::value> values;
    for (usize i{0}; i < args.size(); ++i) {
        if (i >= impl.params.size()) {
            const auto extra{TRY(a_.resolve_value(args[i], src))};
            values.emplace_back(TRY(calls{a_}.variadic_argument(extra, src)));
            continue;
        }
        const use_site site{.what      = use_site::kind::ARGUMENT,
                            .arg_index = i + 1,
                            .callee    = a_.comp_.callee_name(body)};
        const auto     given{TRY(calls{a_}.argument_for(*impl.params[i], args[i], site, src))};
        const auto     coerced{TRY(a_.coerce_to(given, *impl.params[i], src, site))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }
    if (comp::entry{a_.comp_}.tracks_caller(body)) {
        values.emplace_back(TRY(a_.as_runtime(TRY(entry{a_}.call_location(src)), src)));
    }

    a_.comp_.request_body(body);
    auto&      ret{*body.return_type};
    const auto result{a_.builder_.emit_call(body.symbol, std::move(values), ret)};
    if (!result) { return a_.void_value(); }
    return gir::value{*result, ret};
}

auto callables::closure_address(const operand& op, const source& src) -> result<gir::value> {
    if (const auto slot{op.as_opt<slot_value>()}) { return slot->address; }
    auto& type{a_.type_of(op)};
    return a_.spill(TRY(a_.as_runtime(op, src)), type, false).address;
}

auto callables::call_closure(const operand&       callee,
                             instance&            body,
                             gsl::span<const ref> args,
                             const source&        src) -> result<operand> {
    return call_environment(callee, body, args.size(), src, [&](usize i, const auto& site) {
        if (i >= body.params.size()) { return a_.resolve_value(args[i], src); }
        return calls{a_}.argument_for(*body.params[i], args[i], site, src);
    });
}

auto callables::call_closure(const operand&            callee,
                             instance&                 body,
                             gsl::span<const call_arg> args,
                             const source&             src) -> result<operand> {
    return call_environment(callee, body, args.size(), src, [&](usize i, const auto& site) {
        if (i >= body.params.size()) { return result<operand>{args[i].value}; }
        return calls{a_}.argument_beside(*body.params[i], args[i], site, src);
    });
}

template <typename Give>
auto callables::call_environment(
    const operand& callee, instance& body, usize count, const source& src, const Give& give)
    -> result<operand> {
    TRY(a_.require_runtime(src));
    const bool hidden{std::exchange(a_.defaults_hidden_, false)};
    if (!hidden && count < body.params.size()) {
        if (const auto helper{
                TRY(comp::default_args{a_.comp_}.helper_for(body, count, a_.u_, src))}) {
            return call_environment(callee, *helper, count, src, give);
        }
    }
    const auto& impl{body.type->get_data().as<types::function>()};
    if (count != body.params.size() && (!impl.is_variadic || count < body.params.size())) {
        auto takes{counted_arguments(body)};
        if (hidden) { takes.least = takes.most; }
        return a_.comp_.report(a_.u_, src, sema::error::ARITY_MISMATCH, wrong_count(takes, count));
    }

    if (a_.calling_) { a_.callees_.insert_or_assign(*a_.calling_, &body); }
    a_.runs_.emplace_back<body_reach::call>({.to = &body, .at = src});
    TRY(require_runtime_body(body, src));
    auto env{TRY(closure_address(callee, src))};
    env.type.emplace(*impl.params[0]);
    std::vector<gir::value> values{env};
    for (usize i{0}; i < count; ++i) {
        const use_site site{.what      = use_site::kind::ARGUMENT,
                            .arg_index = i + 1,
                            .callee    = a_.comp_.callee_name(body)};
        const auto     given{TRY(give(i, site))};
        if (i >= body.params.size()) {
            values.emplace_back(TRY(calls{a_}.variadic_argument(given, src)));
            continue;
        }
        const auto coerced{TRY(a_.coerce_to(given, *body.params[i], src, site))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }
    if (comp::entry{a_.comp_}.tracks_caller(body)) {
        values.emplace_back(TRY(a_.as_runtime(TRY(entry{a_}.call_location(src)), src)));
    }

    a_.comp_.request_body(body);
    auto&      ret{*body.return_type};
    const auto result{a_.builder_.emit_call(body.symbol, std::move(values), ret)};
    if (!result) { return a_.void_value(); }
    return gir::value{*result, ret};
}

auto callables::known_callable(const operand& op) -> stdx::option<ip::index> {
    const auto index{a_.comptime_value(op)};
    if (!index || known_is<ip::undefined_value>(a_.comp_.constants(), *index)) {
        return stdx::none;
    }
    return index;
}

auto callables::comptime_callable(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    // A `^fn(...)` holds the function the same way, and is never null
    const auto pointer{target.get_data().as_opt<types::pointer>()};
    auto&      signature{pointer ? pointer->underlying : target};
    if (!signature.get_data().is<types::function>()) { return stdx::none; }
    const auto index{known_callable(op)};
    if (const auto fn{op.as_opt<function_ref>()}) { TRY(where{a_}.require_met(*fn->fn, src)); }
    if (index && a_.comp_.const_function(*index)) { return operand{*index}; }
    TRY(reject_thin_closure(a_.type_of(op), target, src));

    // A known closure is its body's copy over the environment
    if (const auto body{a_.comp_.closure_body(a_.type_of(op))}; index && body) {
        const auto& closure{a_.type_of(op).get_data().as<types::closure_t>()};
        TRY(where{a_}.require_met(*body, src));
        if (!erases_to(a_.comp_.ctx(), closure.signature, signature) &&
            &closure.signature != &signature) {
            return stdx::none;
        }
        return operand{TRY(a_.comp_.closure_function(*body, *index))};
    }

    // A generic that captures nothing is its instance for the signature's parameters
    if (const auto generic{op.as_opt<generic_ref>()}; generic && !generic->fn->env) {
        auto&              target_fn{*TRY(
            instance_for_signature(*generic->fn, signature.get_data().as<types::function>(), src))};
        const function_ref instance{&target_fn};
        if (!names_function(instance, signature)) { return stdx::none; }
        return operand{a_.comp_.function_value(target_fn)};
    }

    const auto fn{op.as_opt<function_ref>()};
    if (!fn || fn->fn->env || !names_function(*fn, signature)) { return stdx::none; }
    return operand{a_.comp_.function_value(*fn->fn)};
}

auto callables::instance_for_signature(generic_fn&            g,
                                       const types::function& signature,
                                       const source& src) -> result<gsl::not_null<instance*>> {
    // `I.f` for a signature is the `f` of the impl of `I` its first parameter names
    if (g.dispatch) {
        if (signature.params.empty()) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ARITY_MISMATCH,
                fmt::format("`{}` takes its receiver as its first argument", g.name));
        }
        auto&      first{*signature.params.front()};
        const auto pointee{types::pointee_of(first)};
        auto&      receiver{pointee ? *pointee : first};
        const auto member{TRY(a_.interface_member_of(receiver, *g.dispatch, g.dispatch_name, src))};
        if (const auto generic{member.as_opt<generic_ref>()}) {
            return instance_for_signature(*generic->fn, signature, src);
        }
        if (const auto fn{member.as_opt<function_ref>()}) { return fn->fn; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::NON_CALLABLE_EXPRESSION,
                               fmt::format("`{}` is not a function", g.name));
    }

    const auto& m{*g.owner->uir};
    const auto  takes{counted_arguments(m, g.func)};
    const auto  given{signature.params.size()};
    const auto  receivers{params_marked(m, g.func, flags::PARAM_SELF).size()};
    if (given < takes.least + receivers) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::CLOSURE_SIGNATURE_MISMATCH,
            fmt::format("This generic function needs {} argument{}, and what holds it gives {}",
                        takes.least + receivers,
                        takes.least + receivers == 1 ? "" : "s",
                        given));
    }

    std::vector<call_arg> args;
    for (const auto param : signature.params) {
        args.emplace_back(call_arg{.value = operand{gir::value{gir::local_id{}, *param}}});
    }

    auto binding{TRY(a_.bind_generic(g, args, src))};
    if (a_.comp_.growth_of(g).runaway && !a_.comp_.has_instance(binding.key)) {
        return stdx::err{stop::POISON};
    }
    auto& target_fn{*TRY(comp::generics{a_.comp_}.instance_for(g, std::move(binding)))};
    TRY(a_.note_made_at(g, target_fn, src));
    TRY(a_.comp_.infer_return(target_fn, a_.u_, src));
    return &target_fn;
}

auto callables::reject_thin_closure(types::type& given, types::type& target, const source& src)
    -> result<void> {
    const auto signature{types::signature_of(target)};
    auto&      from{types::pointee_of(given).value_or(given)};
    // A generic closure keeps what it captured in the environment it was made over
    const auto generic{a_.comp_.closure_generic(from)};
    const auto env{generic ? generic->env : stdx::none};
    const auto closure{(env ? *env->type : from).get_data().as_opt<types::closure_t>()};
    if (!signature || signature->erased || !closure || closure->captures.empty()) { return {}; }

    const auto& erased{a_.comp_.ctx().get_function(
        signature->params, signature->return_type, false, signature->conv, true)};
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::CLOSURE_IN_THIN_FN,
        fmt::format("This closure captures '{}', and a `fn` is the address of code alone; type "
                    "what holds it '{}', which carries what it captured too",
                    closure->captures.front().name,
                    a_.comp_.ctx().type_display_name(erased)));
}

auto callables::as_thin_callable(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    const auto pointer{target.get_data().as_opt<types::pointer>()};
    if (pointer && pointer->to_fn_slot) { return stdx::none; }
    auto& signature{pointer ? pointer->underlying : target};
    auto& given{a_.type_of(op)};
    TRY(reject_thin_closure(given, target, src));

    // A generic that captures nothing is its instance for the signature's parameters
    stdx::option<instance&> named;
    if (const auto fn{op.as_opt<function_ref>()}) {
        named = *fn->fn;
    } else if (const auto generic{op.as_opt<generic_ref>()}; generic && !generic->fn->env) {
        named = *TRY(
            instance_for_signature(*generic->fn, signature.get_data().as<types::function>(), src));
    }
    if (named) {
        auto& type{*named->type};
        TRY(where{a_}.require_met(*named, src));
        if (!types::is_fn_assignable(type, signature)) { return stdx::none; }
        TRY(comp::entry{a_.comp_}.reject_tracked_value(*named, a_.u_, src));
        TRY(a_.require_runtime(src));
        a_.comp_.request_body(*named);
        const auto code{a_.constant(a_.comp_.constants().intern(named->symbol, type), type)};
        return operand{gir::value{code.data, pointer ? target : type}};
    }

    // A `fn` is never null, so a `^fn` takes it as it is
    if (!pointer || !types::is_fn_assignable(given, signature)) { return stdx::none; }
    return operand{gir::value{TRY(a_.as_runtime(op, src)).data, target}};
}

auto callables::as_erased_callable(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    if (a_.is_comptime()) { return comptime_callable(op, target, src); }

    // A `^dyn Fn(...)` is the same two words, but nullable
    const auto pointer{target.get_data().as_opt<types::pointer>()};
    auto&      signature{pointer ? pointer->underlying : target};
    const auto erased{signature.get_data().as_opt<types::function>()};
    if (!erased) { return stdx::none; }
    if (!erased->erased) { return as_thin_callable(op, target, src); }

    auto& ctx{a_.comp_.ctx()};

    // A generic's instance for the signature's parameters still has to give its result
    const auto misfit{[&](const types::type& got) -> result<stdx::option<operand>> {
        const auto& have{got.get_data().as<types::function>()};
        const auto  why{types::is_same_unqualified(have.return_type, erased->return_type)
                            ? std::string{"its parameters differ"}
                            : fmt::format("it returns '{}', not '{}'",
                                          ctx.type_display_name(have.return_type),
                                          ctx.type_display_name(erased->return_type))};
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::CLOSURE_SIGNATURE_MISMATCH,
                               fmt::format("This generic function doesn't fit '{}': {}",
                                           ctx.type_display_name(signature),
                                           why));
    }};

    // A function item is its code address, called through a trampoline
    if (const auto fn{op.as_opt<function_ref>()}) {
        auto& thin{*fn->fn->type};
        TRY(where{a_}.require_met(*fn->fn, src));
        if (!erases_to(ctx, thin, signature)) { return stdx::none; }
        TRY(comp::entry{a_.comp_}.reject_tracked_value(*fn->fn, a_.u_, src));
        TRY(a_.require_runtime(src));
        a_.comp_.request_body(*fn->fn);
        const auto code{a_.constant(a_.comp_.constants().intern(fn->fn->symbol, thin), thin)};
        return operand{
            gir::value{a_.builder_.emit_make_callable(code, stdx::none, target), target}};
    }

    // A generic that captures nothing is its instance for the signature's parameters
    if (const auto generic{op.as_opt<generic_ref>()}; generic && !generic->fn->env) {
        auto& target_fn{*TRY(instance_for_signature(*generic->fn, *erased, src))};
        auto& thin{*target_fn.type};
        if (!erases_to(ctx, thin, signature)) { return misfit(thin); }
        TRY(a_.require_runtime(src));
        a_.comp_.request_body(target_fn);
        const auto code{a_.constant(a_.comp_.constants().intern(target_fn.symbol, thin), thin)};
        return operand{
            gir::value{a_.builder_.emit_make_callable(code, stdx::none, target), target}};
    }

    // A closure is its environment's address, and its body is the code
    auto&      given{a_.type_of(op)};
    const bool by_reference{given.get_kind() == types::type_kind::REFERENCE};
    auto&      from{by_reference ? *types::pointee_of(given) : given};
    auto& opaque_ptr{ctx.get_pointer(types::mut::CONSTANT, a_.builtin(types::type_kind::OPAQUE))};
    const auto environment{[&] -> result<gir::value> {
        if (by_reference) { return a_.as_runtime(op, src); }
        const auto address{TRY(closure_address(op, src))};
        return gir::value{a_.builder_.emit_address_of(address, opaque_ptr), opaque_ptr};
    }};
    if (const auto body{a_.comp_.closure_body(from)}) {
        const auto& closure{from.get_data().as<types::closure_t>()};
        TRY(where{a_}.require_met(*body, src));
        // Its body is called as the erased code itself, so it must be ghoti's own
        const auto conv{closure.signature.get_data().as<types::function>().conv};
        if (conv != ast::calling_convention::AUTO ||
            !erases_to(ctx, closure.signature, signature)) {
            return stdx::none;
        }
        TRY(a_.require_runtime(src));
        const auto env{TRY(environment())};
        a_.comp_.request_body(*body);
        return operand{
            gir::value{a_.builder_.emit_make_callable(env, body->symbol, target), target}};
    }

    // A capturing generic is its instance for the signature, over its environment
    if (const auto g{a_.comp_.closure_generic(from)}; g && g->env) {
        auto&       target_fn{*TRY(instance_for_signature(*g, *erased, src))};
        const auto& impl{target_fn.type->get_data().as<types::function>()};
        const auto  params{ctx.pool.get_many_unsafe(impl.params.size() - 1)};
        for (usize i{1}; i < impl.params.size(); ++i) { params[i - 1] = impl.params[i]; }
        auto& visible{ctx.get_function(params, impl.return_type, false, impl.conv, false)};
        if (impl.conv != ast::calling_convention::AUTO || !erases_to(ctx, visible, signature)) {
            return misfit(visible);
        }
        TRY(a_.require_runtime(src));
        const auto env{TRY(environment())};
        a_.comp_.request_body(target_fn);
        return operand{
            gir::value{a_.builder_.emit_make_callable(env, target_fn.symbol, target), target}};
    }

    // A thin function value, such as an `extern fn`, is wrapped the same way
    const auto thin{from.get_data().as_opt<types::function>()};
    if (!thin || thin->erased || !erases_to(ctx, from, signature)) { return stdx::none; }
    const auto code{TRY(a_.as_runtime(op, src))};
    return operand{gir::value{a_.builder_.emit_make_callable(code, stdx::none, target), target}};
}

} // namespace ghoti::sema::analysis
