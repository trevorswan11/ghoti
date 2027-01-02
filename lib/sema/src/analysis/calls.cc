#include "calls.hh"

#include <algorithm>
#include <functional>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "attributes.hh"
#include "bounded_bodies.hh"
#include "bounds.hh"
#include "callables.hh"
#include "default_args.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "generators.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "modules.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "target/cpu.hh"
#include "target/info.hh"
#include "tuples.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "vectors.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

// Whether the local `inst` is written with a function, whose defaults it keeps
[[nodiscard]] auto declares_function(const module_t& m, inst_id inst) -> bool {
    bool       declares{false};
    const auto note{[&](ref value) {
        const auto made{as_inst(value)};
        const auto t{made ? stdx::option<tag>{m.tag_of(*made)} : stdx::none};
        declares = declares || t == tag::func || t == tag::closure;
    }};
    uir::each_operand(m, inst, note, [&](gsl::span<const inst_id> body) {
        if (!body.empty() && m.tag_of(body.back()) == tag::yield) {
            note(m.data_of(body.back()).un.operand);
        }
    });
    return declares;
}

} // namespace

auto calls::analyze_call(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  callee_ref{*rec.ref_field()};
    const auto  modifier{rec.ref_field()};
    const auto  args{rec.refs_field()};
    const auto  pack_mask{rec.words_field()};
    const auto  outer{std::exchange(a_.calling_, inst)};
    const auto  restore{gsl::finally([&] { a_.calling_ = outer; })};
    return with_modifier(modifier, src, [&] -> result<operand> {
        const auto callee_src{
            as_inst(callee_ref).transform([&](inst_id i) { return a_.src_of(i); })};
        const auto resolved{[&] {
            const auto outer_callee{std::exchange(a_.resolving_callee_, as_inst(callee_ref))};
            const auto restore_callee{gsl::finally([&] { a_.resolving_callee_ = outer_callee; })};
            return a_.resolve_value(callee_ref, src);
        }()};
        const auto callee{TRY(resolved)};
        if (const auto callee_inst{as_inst(callee_ref)}) {
            TRY(attributes{a_}.check_testing_ref(*callee_inst, true));
        }

        const bool expands{std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })};

        // `.name(args)` calls the member of whatever type the call is used as
        if (callee.is<enum_literal>() && !expands) { return implicit_call{inst}; }

        // A function bound to a local is a value, which leaves its declaration's defaults behind
        const auto callee_inst{as_inst(callee_ref)};
        a_.defaults_hidden_ = callee_inst &&
                              (a_.mod().tag_of(*callee_inst) == tag::let_value ||
                               a_.mod().tag_of(*callee_inst) == tag::const_local) &&
                              !declares_function(a_.mod(), *callee_inst);
        auto called{call_expanding(callee, args, pack_mask, src, callee_src.value_or(src))};
        a_.defaults_hidden_ = false;
        return called;
    });
}

auto calls::with_modifier(stdx::option<ref>                       modifier,
                          const source&                           src,
                          const std::function<result<operand>()>& call) -> result<operand> {
    if (!modifier) { return call(); }

    // The modifier is a `builtin.CallModifier` known at compile time
    const auto at{
        as_inst(*modifier).transform([&](inst_id i) { return a_.src_of(i); }).value_or(src)};
    const auto  value{[&] {
        const auto scope{a_.comptime_scope()};
        return a_.resolve_value(*modifier, at);
    }()};
    std::string name;
    if (value) {
        if (const auto literal{value->as_opt<enum_literal>()}) {
            name = a_.literal_name(*literal);
        } else if (const auto index{a_.comptime_value(*value)}) {
            if (const auto e{known_as<ip::enum_value>(a_.comp_.constants(), *index)}) {
                name = e->name;
            }
        }
    }

    const auto how{ast::call_modifier_from_name(name)};
    if (!how && !name.empty()) {
        return a_.comp_.report(a_.u_,
                               at,
                               sema::error::UNDECLARED_IDENTIFIER,
                               fmt::format("Type 'CallModifier' has no field named '{}'", name));
    }

    if (!how) {
        return a_.comp_.report(a_.u_,
                               at,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "'@call' modifier must be known at compile time");
    }

    auto made{TRY(called_as(*how, src, call))};
    // One waiting for its type is made that way once it has it
    if (const auto cast{made.as_opt<cast_ref>()}; cast && cast->waiting) {
        a_.waiting_calls_[*cast->waiting].how.emplace(*how);
    }
    return made;
}

auto calls::called_as(ast::call_modifier                      how,
                      const source&                           src,
                      const std::function<result<operand>()>& call) -> result<operand> {
    if (how == ast::call_modifier::AUTO) { return call(); }
    if (how == ast::call_modifier::COMPILE_TIME) {
        auto folded{[&] {
            const auto scope{a_.comptime_scope()};
            return call();
        }()};
        if (!folded && folded.error() == stop::RUNTIME) {
            return a_.comp_.report_runtime_need(
                a_.u_,
                stdx::none,
                sema::error::COMPTIME_EVALUATION_FAILED,
                "'@call(.compile_time, ...)': this call can't be evaluated at compile time");
        }

        return folded;
    }

    auto result{TRY(call())};
    if (result.is<cast_ref>()) { return result; }
    if (a_.is_comptime()) { return result; }
    if (const auto marked{a_.builder_.mark_last_call(how)}) {
        a_.comp_.note_modified_call(modified_call{
            .owner = &a_.u_, .at = src, .caller = a_.gir_fn_.get(), .call = &*marked});
    }

    return result;
}

auto calls::call_expanding(const operand&       callee,
                           gsl::span<const ref> args,
                           gsl::span<const u32> pack_mask,
                           const source&        src,
                           const source&        callee_src) -> result<operand> {
    const bool expands{std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })};
    if (!expands) { return call_operand(callee, args, src, callee_src); }

    if (const auto set{callee.as_opt<method_set>()}) {
        const auto picked{TRY(method_sets{a_}.pick(*set, args, pack_mask, false, src))};
        if (!picked) { return method_sets{a_}.report_unpicked(*set, callee_src, true); }
        return call_expanding(TRY(method_sets{a_}.method(*set, *picked, callee_src)),
                              args,
                              pack_mask,
                              src,
                              callee_src);
    }

    // `f(rest...)` passes each of the pack's values as an argument of its own
    const auto generic{callee.as_opt<generic_ref>()};
    const auto function{callee.as_opt<function_ref>()};
    auto       values{TRY(expanded_args(args, pack_mask, src))};
    if (generic) { return a_.call_generic(*generic->fn, std::move(values), src, callee_src); }
    if (function) { return call_expanded(*function->fn, std::move(values), src, callee_src); }

    if (const auto held{TRY(held_callable(callee, src))}) {
        // A generic's own type is a function's too, though its call picks an instance
        const auto& behind{a_.type_of(*held)};
        if (!behind.get_data().is<types::function>() || behind.is_generic_value()) {
            return call_expanding(*held, args, pack_mask, src, callee_src);
        }
        return call_value(TRY(a_.as_runtime(*held, src)),
                          a_.type_of(*held).get_data().as<types::function>(),
                          values,
                          src);
    }

    // A closure takes them after the environment it holds, a known one as its body's copy
    const auto known{a_.is_comptime() ? callables{a_}.known_callable(callee) : stdx::none};
    if (const auto body{a_.comp_.closure_body(a_.type_of(callee))}) {
        if (!known) { return callables{a_}.call_closure(callee, *body, values, src); }
        const auto copy{TRY(a_.comp_.closure_function(*body, *known))};
        return call_expanded(*a_.comp_.const_function(copy), std::move(values), src, callee_src);
    }
    if (const auto target{known ? a_.comp_.const_function(*known) : stdx::none}) {
        return call_expanded(*target, std::move(values), src, callee_src);
    }
    if (const auto g{a_.comp_.closure_generic(a_.type_of(callee))}) {
        if (!g->env) { return a_.call_generic(*g, std::move(values), src, callee_src); }
        TRY(a_.require_runtime(src));
        const auto env{TRY(callables{a_}.closure_address(callee, src))};
        return a_.call_generic(*g, std::move(values), src, callee_src, env);
    }

    // A function value takes the values in order, as its type lists them
    auto&      callee_type{a_.type_of(callee)};
    const auto pointee{callee_type.get_data().as_opt<types::pointer>()};
    const auto fn_type{
        (pointee ? pointee->underlying : callee_type).get_data().as_opt<types::function>()};
    if (!fn_type || a_.is_comptime()) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::PACK_USE_OUT_OF_POSITION,
            "A pack or tuple is spread only into a call of a function, a generic "
            "or a function value");
    }
    return call_value(TRY(a_.as_runtime(callee, src)), *fn_type, values, src);
}

auto calls::held_callable(const operand& callee, const source& src)
    -> result<stdx::option<operand>> {
    const auto& type{a_.type_of(callee)};
    if (type.get_kind() != types::type_kind::REFERENCE && !types::is_fn_slot_pointer(type)) {
        return stdx::option<operand>{};
    }
    auto&      held{*types::pointee_of(type)};
    const bool closure{a_.comp_.closure_body(held) || a_.comp_.closure_generic(held)};
    // A reference to a reference is read once for each
    const bool nested{type.get_kind() == types::type_kind::REFERENCE &&
                      held.get_kind() == types::type_kind::REFERENCE};
    if (!closure && !nested &&
        (held.get_kind() != types::type_kind::FUNCTION || held.is_generic_value())) {
        return stdx::option<operand>{};
    }
    if (a_.is_comptime()) { return a_.comptime_deref(callee, src); }
    // A closure is called through where it is, never through a copy of what it captured
    if (closure) {
        const auto at{TRY(a_.pointer_place(callee, src))};
        return stdx::option<operand>{slot_value{.address = at.address, .type = &held}};
    }
    return stdx::option<operand>{operand{a_.load(TRY(a_.pointer_place(callee, src)))}};
}

auto calls::expanded_args(gsl::span<const ref> args,
                          gsl::span<const u32> pack_mask,
                          const source&        src) -> result<std::vector<call_arg>> {
    std::vector<call_arg> values;
    for (usize i{0}; i < args.size(); ++i) {
        const bool spread{(pack_mask[i / 32] & (1U << (i % 32))) != 0};
        if (!spread) {
            values.emplace_back(
                call_arg{.value = TRY(a_.resolve_value(args[i], src)), .written = args[i]});
            continue;
        }

        for (auto& element : TRY(initializers{a_}.spread_values(args[i], src))) {
            values.emplace_back(call_arg{.value = std::move(element), .written = stdx::none});
        }
    }

    return values;
}

auto calls::call_expanded(instance&             target,
                          std::vector<call_arg> values,
                          const source&         src,
                          const source&         callee_src) -> result<operand> {
    const bool variadic{target.type->get_data().as<types::function>().is_variadic};
    if (!variadic && values.size() < target.params.size()) {
        if (const auto helper{
                TRY(comp::default_args{a_.comp_}.helper_for(target, values.size(), a_.u_, src))}) {
            return call_expanded(*helper, std::move(values), src, callee_src);
        }
    }
    // The fixed parameters take the expanded values in order, and a C-variadic tail the rest
    if (values.size() < target.params.size() ||
        (!variadic && values.size() != target.params.size())) {
        return report_count(target, values.size(), false, callee_src);
    }

    std::vector<operand> operands;
    operands.reserve(values.size());
    for (usize i{0}; i < values.size(); ++i) {
        if (i >= target.params.size()) {
            operands.emplace_back(std::move(values[i].value));
            continue;
        }
        const use_site site{.what      = use_site::kind::ARGUMENT,
                            .arg_index = i + 1,
                            .callee    = a_.comp_.callee_name(target)};
        operands.emplace_back(TRY(argument_beside(*target.params[i], values[i], site, src)));
    }
    return a_.call_following_poly(target, std::move(operands), src, false);
}

auto calls::call_operand(const operand&       callee,
                         gsl::span<const ref> args,
                         const source&        src,
                         const source&        callee_src) -> result<operand> {
    if (const auto set{callee.as_opt<method_set>()}) {
        const auto picked{TRY(method_sets{a_}.pick(*set, args, {}, false, src))};
        if (!picked) { return method_sets{a_}.report_unpicked(*set, callee_src, true); }
        return call_operand(
            TRY(method_sets{a_}.method(*set, *picked, callee_src)), args, src, callee_src);
    }
    if (const auto generic{callee.as_opt<generic_ref>()}) {
        std::vector<call_arg> values;
        for (const auto arg : args) {
            values.emplace_back(call_arg{.value = TRY(a_.resolve_value(arg, src)), .written = arg});
        }

        return a_.call_generic(*generic->fn, std::move(values), src, callee_src);
    }

    // A function reached through a reference or a slot's address is called as the one held there
    if (const auto held{TRY(held_callable(callee, src))}) {
        return call_operand(*held, args, src, callee_src);
    }

    if (const auto body{a_.comp_.closure_body(a_.type_of(callee))}) {
        // A known closure runs at compile time as its body's copy over the environment
        if (const auto env{callables{a_}.known_callable(callee)}; env && a_.is_comptime()) {
            const auto copy{TRY(a_.comp_.closure_function(*body, *env))};
            return call_function(*a_.comp_.const_function(copy), args, src, callee_src, false);
        }
        return callables{a_}.call_closure(callee, *body, args, src);
    }

    // A compile-time function value calls its own copy directly
    if (const auto index{a_.comptime_value(callee)}) {
        if (const auto target{a_.comp_.const_function(*index)}) {
            return call_function(*target, args, src, callee_src, false);
        }
    }

    // A capturing local generic is called through the environment its binding holds
    if (const auto g{a_.comp_.closure_generic(a_.type_of(callee))}) {
        std::vector<call_arg> values;
        for (const auto arg : args) {
            values.emplace_back(call_arg{.value = TRY(a_.resolve_value(arg, src)), .written = arg});
        }

        // A generic that captures nothing is its instances, called directly
        if (!g->env) { return a_.call_generic(*g, std::move(values), src, callee_src); }
        TRY(a_.require_runtime(src));
        const auto env{TRY(callables{a_}.closure_address(callee, src))};
        return a_.call_generic(*g, std::move(values), src, callee_src, env);
    }

    const auto fn{callee.as_opt<function_ref>()};
    if (!fn) {
        // A function value or `^fn(...)` is called through
        auto&      callee_type{a_.type_of(callee)};
        const auto pointee{callee_type.get_data().as_opt<types::pointer>()};
        const auto fn_type{
            (pointee ? pointee->underlying : callee_type).get_data().as_opt<types::function>()};
        if (callee_type.is_poison()) { return stdx::err{stop::POISON}; }
        if (!fn_type && !a_.comp_.closure_body(callee_type) &&
            callee_type.get_kind() != types::type_kind::CLOSURE) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::NON_CALLABLE_EXPRESSION,
                                   fmt::format("Expression of type '{}' is not callable",
                                               a_.comp_.ctx().type_display_name(callee_type)));
        }

        // A function value only the running program holds is called when the code runs
        if (!fn_type || a_.is_comptime()) { return a_.comp_.needs_runtime(a_.u_, src); }

        return call_value(TRY(a_.as_runtime(callee, src)), *fn_type, args, src);
    }

    if (fn->fn->env) { return callables{a_}.call_thunk(*fn->fn, args, src); }
    return call_function(*fn->fn, args, src, callee_src, false);
}

auto calls::analyze_field_call(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  object_ref{*rec.ref_field()};
    const auto  name{rec.str_field()};
    rec.skip_u32();
    const auto modifier{rec.ref_field()};
    const auto args{rec.refs_field()};
    const auto pack_mask{rec.words_field()};
    const auto outer{std::exchange(a_.calling_, inst)};
    const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
    return with_modifier(modifier, src, [&] {
        return field_call_unmodified(inst, object_ref, name, args, pack_mask);
    });
}

auto calls::field_call_unmodified(inst_id              inst,
                                  ref                  object_ref,
                                  std::string_view     name,
                                  gsl::span<const ref> args,
                                  gsl::span<const u32> pack_mask) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    const auto  object{TRY(tuples{a_}.resolve_object(object_ref, src))};

    // A module's function is called like one declared here
    if (const auto m{object.as_opt<module_ref>()}) {
        const auto member{TRY(modules{a_}.module_member(*m, name, src))};
        const auto decl{modules{a_}.module_decl(*m, name)};
        if (const auto testing{decl ? attributes{a_}.testing_name(*m->target, *decl)
                                    : stdx::none}) {
            TRY(attributes{a_}.check_testing_use(*testing, true, src));
        }

        return call_expanding(member, args, pack_mask, src, src);
    }

    const bool expands{std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })};
    const auto index{a_.comptime_value(object)};
    if (!index || !a_.comp_.constants().is_type(*index)) {
        if (const auto through_vtable{
                TRY(dyn_objects{a_}.call_dyn(inst, object, name, args, src))}) {
            return *through_vtable;
        }
        if (const auto through_bounds{
                TRY(bounded_bodies{a_}.call_stand_in(object, name, args, src))}) {
            return *through_bounds;
        }

        // A bounded type's method is its bound's, whatever else the type has by that name
        if (const auto bounded{TRY(bounds{a_}.receiver_of(object, name, src))};
            bounded && !named_by_impl(*bounded, name)) {
            if (bounded->among) {
                const auto picked{
                    TRY(method_sets{a_}.pick(*bounded->among, args, pack_mask, true, src))};
                if (!picked) { return implicit_call{inst}; }
                return a_.call_method(
                    *bounded->owner, object_ref, name, args, pack_mask, src, *picked);
            }
            return a_.call_method(
                *bounded->owner, object_ref, name, args, pack_mask, src, *bounded->iface);
        }

        const auto owner{a_.receiver_type(object)};
        if (!owner) {
            if (object.is<pack_ref>()) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::PACK_USE_OUT_OF_POSITION,
                    "A parameter pack is not a value; use 'rest.len', 'rest[k]', "
                    "'rest...', or an `unroll for` iterable");
            }
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::NON_CALLABLE_EXPRESSION,
                                   fmt::format("'{}' has no method to call", name));
        }

        // `s.f()` of a field holding a function calls through the function value
        const auto st{owner->get_data().as_opt<types::struct_t>()};
        const auto un{owner->get_data().as_opt<types::union_t>()};
        if ((st && std::ranges::contains(st->field_names, name)) ||
            (un && std::ranges::contains(un->field_names, name))) {
            return call_through_field(object_ref, name, args, pack_mask, src);
        }

        // The arguments pick among several impls' methods, else the type the call must return does
        if (const auto set{TRY(method_sets{a_}.of(*owner, name, src))}) {
            const auto picked{TRY(method_sets{a_}.pick(*set, args, pack_mask, true, src))};
            if (!picked) { return implicit_call{inst}; }
            return a_.call_method(*owner, object_ref, name, args, pack_mask, src, *picked);
        }

        // In an impl, `self.f()` is the type's own `f`, or the interface's where it has none
        stdx::option<types::type&> through;
        if (a_.impl_ && a_.impl_->interface && a_.impl_->target.get() == &*owner) {
            const auto iface{a_.comp_.nominal_of(*a_.impl_->interface)};
            const bool declared{iface &&
                                std::ranges::contains(comp::dyn{a_.comp_}.interface_methods(*iface),
                                                      name,
                                                      &interface_method::name)};
            if (declared && !TRY(comp::impls{a_.comp_}.has_own(a_.u_, *owner, name))) {
                through.emplace(*a_.impl_->interface);
            }
        }
        return a_.call_method(*owner, object_ref, name, args, pack_mask, src, through);
    }

    // A type's own function is called like any other, packs spread into its arguments
    if (expands) {
        auto&      owner{a_.comp_.constants().type_at(*index)};
        const auto member{TRY(bounds{a_}.member_of(owner, name, src))};
        if (const auto set{member.as_opt<method_set>()}) {
            const auto picked{TRY(method_sets{a_}.pick(*set, args, pack_mask, false, src))};
            if (!picked) { return implicit_call{inst}; }
            return call_expanding(
                TRY(method_sets{a_}.method(*set, *picked, src)), args, pack_mask, src, src);
        }
        return call_expanding(member, args, pack_mask, src, src);
    }

    auto& owner{a_.comp_.constants().type_at(*index)};

    // `I.f(x, ...)` is the `f` of `x`'s impl of `I`, which `x.f(...)` may not single out
    if (const auto iface{owner.get_kind() == types::type_kind::INTERFACE
                             ? a_.comp_.nominal_of(owner)
                             : stdx::none};
        iface && !args.empty() &&
        std::ranges::any_of(comp::dyn{a_.comp_}.interface_methods(*iface), [&](const auto& m) {
            return m.name == name && shape_of_signature(*iface->owner->uir, m.func).has_self;
        })) {
        return a_.call_through_interface(owner, inst, name, args, pack_mask, src);
    }

    const auto before{a_.comp_.reported().size()};
    auto       result{call_type_member(inst, owner, name, args, src)};
    if (!result) { bounds{a_}.explain_shared_name(owner, name, before, src); }
    return result;
}

auto calls::call_type_member(inst_id              inst,
                             types::type&         owner,
                             std::string_view     name,
                             gsl::span<const ref> args,
                             const source&        src) -> result<operand> {
    auto member{TRY(bounds{a_}.member_of(owner, name, src))};
    if (const auto set{member.as_opt<method_set>()}) {
        const auto picked{TRY(method_sets{a_}.pick(*set, args, {}, false, src))};
        if (!picked) { return implicit_call{inst}; }
        member = TRY(method_sets{a_}.method(*set, *picked, src));
    }
    if (const auto generic{member.as_opt<generic_ref>()}) {
        std::vector<call_arg> values;
        for (const auto arg : args) {
            values.emplace_back(call_arg{.value = TRY(a_.resolve_value(arg, src)), .written = arg});
        }

        return a_.call_generic(*generic->fn, std::move(values), src, src);
    }

    const auto fn{member.as_opt<function_ref>()};
    if (!fn) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::NON_CALLABLE_EXPRESSION,
                               fmt::format("Member '{}' is not callable", name));
    }

    // A plain type's static function is called by name, a ctor instance's or a method directly
    const auto n{a_.comp_.nominal_of(owner)};
    const bool by_name{!fn->fn->self_modifier && !(n && n->in_call)};
    return call_function(*fn->fn, args, src, src, by_name);
}

auto calls::named_by_impl(const bounds::bounded_receiver& bounded, std::string_view name) const
    -> bool {
    if (!a_.impl_ || !a_.impl_->interface || a_.impl_->interface.raw() == bounded.iface.get()) {
        return false;
    }
    const auto iface{a_.comp_.nominal_of(*a_.impl_->interface)};
    return iface && a_.impl_->target == bounded.owner &&
           comp::impls{a_.comp_}.interface_names(*iface, name);
}

auto calls::call_through_field(ref                  object_ref,
                               std::string_view     name,
                               gsl::span<const ref> args,
                               gsl::span<const u32> pack_mask,
                               const source&        src) -> result<operand> {
    // A known aggregate's field holds a known function, which is called directly
    if (const auto known{a_.comptime_value(TRY(a_.resolve(object_ref, src)))};
        known && !known_is<ip::memory_value>(a_.comp_.constants(), *known)) {
        const auto field{TRY(a_.comptime_field(*known, name, src))};
        return call_expanding(field, args, pack_mask, src, src);
    }

    // One in compile-time memory, or reached through a pointer to it, holds its function there
    if (a_.is_comptime()) {
        const auto held{TRY([&] -> result<operand> {
            if (const auto memory{TRY(a_.memory_receiver(object_ref, src))}) {
                return a_.comptime_field_place(*memory, name, src);
            }
            return a_.field_value(object_ref, name, src, false);
        }())};
        const auto field{held.is<comptime_place>() ? a_.load_comptime(held.as<comptime_place>())
                                                   : held};
        return call_expanding(field, args, pack_mask, src, src);
    }

    TRY(a_.require_runtime(src));
    const auto base{TRY(a_.address_of(object_ref, src))};
    const auto field{TRY(a_.field_place(base, name, src))};
    auto&      field_type{*field.pointee};

    // A closure field is called through the environment it holds
    if (a_.comp_.closure_body(field_type) || a_.comp_.closure_generic(field_type)) {
        const slot_value env{.address = field.address, .type = &field_type};
        return call_expanding(env, args, pack_mask, src, src);
    }

    // One holding a function's address is read before the function is called through it
    if (field_type.get_kind() == types::type_kind::REFERENCE ||
        types::is_fn_slot_pointer(field_type)) {
        return call_expanding(operand{TRY(a_.read(field, src))}, args, pack_mask, src, src);
    }

    const auto pointer{field_type.get_data().as_opt<types::pointer>()};
    const auto fn{
        (pointer ? pointer->underlying : field_type).get_data().as_opt<types::function>()};
    if (!fn) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::NON_CALLABLE_EXPRESSION,
                               fmt::format("Expression of type '{}' is not callable",
                                           a_.comp_.ctx().type_display_name(field_type)));
    }
    // A pack or tuple spread into the call gives one argument per value
    if (std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })) {
        const auto values{TRY(expanded_args(args, pack_mask, src))};
        return call_value(TRY(a_.read(field, src)), *fn, values, src);
    }
    return call_value(TRY(a_.read(field, src)), *fn, args, src);
}

auto calls::borrow_copy(const operand& value, types::type& type, const source& src)
    -> result<operand> {
    // One only compile time has, as a type, is borrowed at compile time wherever the call is
    auto&      ref_type{a_.comp_.ctx().get_reference(types::mut::CONSTANT, type)};
    const bool comptime_only{types::only_at_comptime(type)};
    if (const auto known{a_.comptime_value(value)}; known && (a_.is_comptime() || comptime_only)) {
        return operand{a_.comp_.constants().intern(
            ip::address_value{.symbol = {}, .pointee = {*known}}, ref_type)};
    }
    TRY(a_.require_runtime(src));
    const auto slot{a_.spill(TRY(a_.as_runtime(value, src)), type, false)};
    return operand{gir::value{a_.builder_.emit_address_of(slot.address, ref_type), ref_type}};
}

auto calls::reads_bits(ref written, const source& src) -> result<bool> {
    const auto inst{as_inst(written)};
    if (!inst || a_.is_comptime()) { return false; }
    const auto t{a_.mod().tag_of(*inst)};
    if (t == tag::field_val) {
        return is_bit_packed(a_.type_of(TRY(a_.resolve(*a_.record(*inst).ref_field(), src))));
    }
    if (t != tag::load) { return false; }
    const auto held{TRY(a_.resolve(a_.mod().data_of(*inst).un.operand, src))};
    const auto at{held.as_opt<place>()};
    if (!at || (!at->pending && !at->address.type)) { return false; }
    const auto settled{at->pending ? a_.settle(*at) : *at};
    return settled.packed || settled.lane;
}

auto calls::borrow_side(const operand& given, stdx::option<ref> written, const source& src)
    -> result<operand> {
    auto& type{a_.type_of(given)};
    if (type.get_kind() == types::type_kind::REFERENCE) { return given; }
    if (written && !TRY(reads_bits(*written, src))) {
        auto        stored{TRY(a_.resolve(*written, src))};
        const auto& stored_type{a_.type_of(stored)};
        if (stored_type.get_kind() == types::type_kind::REFERENCE &&
            types::is_same_unqualified(*types::pointee_of(stored_type), type)) {
            return stored;
        }
        const auto& ref_type{a_.comp_.ctx().get_reference(types::mut::CONSTANT, type)};
        if (auto in_place{TRY(
                borrow_argument(ref_type, *written, {.what = use_site::kind::ARGUMENT}, src))}) {
            return *in_place;
        }
    }
    return borrow_copy(given, type, src);
}

auto calls::borrow_argument(const types::type& param,
                            ref                arg,
                            const use_site&    site,
                            const source&      src) -> result<stdx::option<operand>> {
    // Only a read-only reference borrows implicitly; `&mut` stays written at the call
    const auto reference{param.get_data().as_opt<types::reference>()};
    if (!reference || param.get_key().get_mut() != types::mut::CONSTANT) {
        return stdx::option<operand>{};
    }
    auto&      underlying{reference->underlying};
    auto&      ref_type{a_.comp_.ctx().get_reference(types::mut::CONSTANT, underlying)};
    const auto given{TRY(a_.resolve(arg, src))};

    // A copy of the value, which lives for the call
    const auto borrow_copy{[&](const operand& value) -> result<stdx::option<operand>> {
        return stdx::option<operand>{TRY(this->borrow_copy(value, underlying, src))};
    }};
    // A reference assumes its referent is naturally aligned, which a `^align(1)` place isn't
    const auto under_aligned{[&](const place& at) -> result<bool> {
        if (!at.alignment) { return false; }
        const auto natural{TRY(a_.effective_alignment(underlying, stdx::none, src))};
        return types::to_bytes(*at.alignment) < types::to_bytes(natural);
    }};

    if (types::is_same_unqualified(a_.type_of(given), underlying)) {
        if (types::only_at_comptime(underlying)) {
            return borrow_copy(TRY(a_.resolve_value(arg, src)));
        }

        // An element or field read by value is borrowed where it lives, not from the read's copy
        if (const auto at{TRY(read_place(arg, src))}) {
            if (TRY(under_aligned(*at))) { return borrow_copy(TRY(a_.resolve_value(arg, src))); }
            return stdx::option<operand>{
                gir::value{a_.builder_.emit_address_of(at->address, ref_type), ref_type}};
        }

        // A read through a pointer is borrowed where the pointer points, if that's aligned
        const auto inst{as_inst(arg)};
        if (inst && a_.gir_fn_ && !a_.is_comptime() &&
            (a_.mod().tag_of(*inst) == tag::load || a_.mod().tag_of(*inst) == tag::deref) &&
            (given.is<gir::value>() || given.is<place>())) {
            const auto stored{TRY(a_.address_of(arg, src))};
            if (TRY(under_aligned(stored))) { return borrow_copy(TRY(a_.resolve_value(arg, src))); }
        }
        return stdx::option<operand>{TRY(a_.reference_to(arg, 0, false, src))};
    }

    // A value with no type of its own can only mean a `T` of its kind, which lives for the call.
    // One of another kind is left to the conversion, which reports it against the `&T`
    const bool untyped{(a_.awaits_type(given) && a_.untyped_takes(given, underlying)) ||
                       (types::is_comptime_numeric(a_.type_of(given).get_kind()) &&
                        types::is_numeric(underlying.get_kind()))};
    // An array, like a string literal, lends the slice of it a `&[]T` reads
    const bool sliced{a_.type_of(given).get_kind() == types::type_kind::ARRAY &&
                      underlying.get_kind() == types::type_kind::SLICE};
    if (!untyped && !sliced) { return stdx::option<operand>{}; }
    const auto written{TRY(a_.resolve_value(arg, src))};
    return borrow_copy(TRY(a_.coerce_to(written, underlying, src, site)));
}

auto calls::read_place(ref arg, const source& src, bool globals) -> result<stdx::option<place>> {
    const auto inst{as_inst(arg)};
    if (!inst || a_.is_comptime() || !a_.gir_fn_) { return stdx::option<place>{}; }

    // Only what a runtime body holds has a place; known values and compile-time memory don't
    const auto runtime{[&](const operand& op) {
        return op.is<gir::value>() || op.is<place>() || op.is<slot_value>() ||
               (globals && (op.is<global_ref>() || op.is<global_const>()));
    }};
    // The object's own place when it's an element or field too, else where it's stored
    const auto object_place{[&](ref object_ref) -> result<place> {
        if (const auto inner{TRY(read_place(object_ref, src, globals))}) { return *inner; }
        return a_.address_of(object_ref, src);
    }};
    const auto usable{[](const place& at) -> stdx::option<place> {
        if (at.packed || at.lane || at.pending) { return stdx::none; }
        return at;
    }};

    switch (a_.mod().tag_of(*inst)) {
    // A read of what an aggregate's `*r` names, which lives where `r` points
    case tag::load: {
        const auto target{TRY(a_.resolve(a_.mod().data_of(*inst).un.operand, src))};
        const auto slot{target.as_opt<slot_value>()};
        if (!slot) { return stdx::option<place>{}; }
        return usable(place{.address = slot->address, .pointee = slot->type, .is_mutable = false});
    }
    case tag::elem_val: {
        const auto& d{a_.mod().data_of(*inst)};
        const auto  object{TRY(a_.resolve(d.bin.lhs, src))};
        if (!runtime(object) || vectors{a_}.vector_read(a_.type_of(object))) {
            return stdx::option<place>{};
        }
        const auto base{TRY(object_place(d.bin.lhs))};
        return usable(TRY(a_.elem_place(base, d.bin.rhs, src)));
    }
    case tag::field_val: {
        auto       rec{a_.record(*inst)};
        const auto object_ref{*rec.ref_field()};
        const auto name{rec.str_field()};
        const auto object{TRY(a_.resolve(object_ref, src))};
        if (!runtime(object) || is_bit_packed(a_.type_of(object)) ||
            a_.comp_.closure_body(a_.type_of(object))) {
            return stdx::option<place>{};
        }
        const auto stored{TRY(object_place(object_ref))};
        const auto base{TRY(a_.through_pointer(stored, src))};
        // An array's `len` and `ptr` are computed, not stored
        if (base.pointee->get_kind() == types::type_kind::ARRAY) { return stdx::option<place>{}; }
        // Named where the field is written, not at the call it is an argument of
        return usable(TRY(a_.field_place(base, name, a_.src_of(*inst))));
    }
    default: return stdx::option<place>{};
    }
}

auto calls::argument_beside(const types::type& param,
                            const call_arg&    arg,
                            const use_site&    site,
                            const source&      src) -> result<operand> {
    // One written beside a spread is lent as it is in any other call
    return arg.written ? argument_for(param, *arg.written, site, src) : result<operand>{arg.value};
}

auto calls::argument_for(const types::type& param, ref arg, const use_site& site, const source& src)
    -> result<operand> {
    if (auto borrowed{TRY(borrow_argument(param, arg, site, src))}) {
        a_.note_borrowed_argument(arg);
        return *borrowed;
    }
    // A `dyn Fn` points at the closure it is made from, which stays the caller's
    if (const auto fn{param.get_data().as_opt<types::function>()}; fn && fn->erased) {
        a_.note_borrowed_argument(arg);
    }
    return a_.resolve_value(arg, src);
}

auto calls::call_value(const gir::value&         callee,
                       const types::function&    fn,
                       gsl::span<const call_arg> args,
                       const source&             src) -> result<operand> {
    return call_value_with(callee, fn, args.size(), src, [&](usize i, const auto& site) {
        if (i >= fn.params.size()) { return result<operand>{args[i].value}; }
        return argument_beside(*fn.params[i], args[i], site, src);
    });
}

auto calls::call_value(const gir::value&      callee,
                       const types::function& fn,
                       gsl::span<const ref>   args,
                       const source&          src) -> result<operand> {
    return call_value_with(callee, fn, args.size(), src, [&](usize i, const auto& site) {
        if (i >= fn.params.size()) { return a_.resolve_value(args[i], src); }
        return argument_for(*fn.params[i], args[i], site, src);
    });
}

template <typename Give>
auto calls::call_value_with(const gir::value&      callee,
                            const types::function& fn,
                            usize                  count,
                            const source&          src,
                            const Give&            give) -> result<operand> {
    TRY(check_value_arity(fn, count, src));
    std::vector<gir::value> values;
    values.reserve(count);
    for (usize i{0}; i < count; ++i) {
        const use_site site{.what = use_site::kind::ARGUMENT, .arg_index = i + 1};
        const auto     given{TRY(give(i, site))};
        if (i >= fn.params.size()) {
            values.emplace_back(TRY(variadic_argument(given, src)));
            continue;
        }
        const auto coerced{TRY(a_.coerce_to(given, *fn.params[i], src, site))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }
    return indirect_call(callee, fn, std::move(values));
}

auto calls::check_value_arity(const types::function& fn, usize given, const source& src)
    -> result<void> {
    const argument_count takes{
        .least = fn.params.size(), .most = fn.params.size(), .open = fn.is_variadic};
    if (takes.takes(given)) { return {}; }
    return a_.comp_.report(a_.u_, src, sema::error::ARITY_MISMATCH, wrong_count(takes, given));
}

auto calls::indirect_call(const gir::value&       callee,
                          const types::function&  fn,
                          std::vector<gir::value> values) -> operand {
    auto&      ret{fn.return_type};
    const auto result{a_.builder_.emit_indirect_call(callee, std::move(values), ret)};
    if (!result) { return a_.void_value(); }
    return gir::value{*result, ret};
}

auto calls::call_function(instance&            target,
                          gsl::span<const ref> args,
                          const source&        src,
                          const source&        callee_src,
                          bool                 through_member) -> result<operand> {
    // A call that leaves off defaults which run code goes to a helper made for it
    const bool           hidden{std::exchange(a_.defaults_hidden_, false)};
    const bool           variadic{target.type->get_data().as<types::function>().is_variadic};
    std::vector<operand> defaults;
    if (!variadic && !hidden && args.size() < target.params.size()) {
        defaults = TRY(literal_defaults(target, args.size()));
    }
    if (!variadic && !hidden && args.size() + defaults.size() < target.params.size()) {
        if (const auto helper{
                TRY(comp::default_args{a_.comp_}.helper_for(target, args.size(), a_.u_, src))}) {
            return call_function(*helper, args, src, callee_src, through_member);
        }
    }

    // A C-variadic function takes any arguments after its parameters
    if (variadic && args.size() < target.params.size()) {
        return report_count(target, args.size(), false, callee_src);
    }

    if (!variadic && args.size() + defaults.size() != target.params.size()) {
        lsp_index{a_}.note_expected_arguments(target.type->get_data().as<types::function>().params,
                                              args);
        return report_count(target, args.size(), hidden, callee_src);
    }

    std::vector<operand> values;
    values.reserve(args.size());
    for (usize i{0}; i < args.size(); ++i) {
        // An array in comptime memory passed for a slice is viewed where it lies
        if (a_.is_comptime() && i < target.params.size() &&
            target.params[i]->get_kind() == types::type_kind::SLICE) {
            const auto given{TRY(a_.resolve(args[i], src))};
            if (const auto view{given.is<comptime_place>() ? TRY(a_.view_of(given, src))
                                                           : stdx::none}) {
                values.emplace_back(a_.memory_slice(*view, 0, view->len));
                continue;
            }
        }

        if (i < target.params.size()) {
            const use_site site{.what      = use_site::kind::ARGUMENT,
                                .arg_index = written_position(target, i),
                                .callee    = a_.comp_.callee_name(target)};
            values.emplace_back(TRY(argument_for(*target.params[i], args[i], site, src)));
            continue;
        }
        values.emplace_back(TRY(a_.resolve_value(args[i], src)));
    }
    std::ranges::move(defaults, std::back_inserter(values));

    a_.written_args_ = args;
    return a_.call_following_poly(target, std::move(values), src, through_member);
}

auto calls::report_count(const instance& target, usize given, bool hidden, const source& src)
    -> stdx::err<stop> {
    // One called through its type lists its receiver, which isn't counted
    auto count{counted_arguments(target)};
    // A C-variadic function's defaults are never filled in
    const bool variadic{target.type->get_data().as<types::function>().is_variadic};
    if (hidden || variadic) { count.least = count.most; }
    const usize receiver{target.self_modifier && given != 0 ? 1UZ : 0UZ};
    if (target.self_modifier && receiver == 0) { ++count.least, ++count.most; }
    return a_.comp_.report(
        a_.u_, src, sema::error::ARITY_MISMATCH, wrong_count(count, given - receiver));
}

auto calls::literal_defaults(instance& target, usize given) -> result<std::vector<operand>> {
    std::vector<operand> values;
    const auto&          m{*target.owner->uir};
    // An instance of a generic settles its own, and one behind an environment has it to pass
    if (!target.bindings.empty() || target.env || target.is_extern()) { return values; }
    record_reader rec{m, m.data_of(target.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    if (params.size() != target.params.size()) { return values; }

    std::vector<gsl::span<const inst_id>> bodies;
    for (const auto param : params | std::views::drop(given)) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body();
        bodies.emplace_back(p.body_field());
        if (!is_literal_default(m, bodies.back())) { return values; }
    }
    analyzer own{a_.comp_, *target.owner};
    for (const auto body : bodies) {
        const auto value{TRY(own.eval_comptime(body))};
        values.emplace_back(TRY(own.coerce_to(value,
                                              *target.params[given + values.size()],
                                              m.src_of(body.back()),
                                              {.what = use_site::kind::STORE})));
    }
    return values;
}

auto calls::variadic_argument(const operand& given, const source& src) -> result<gir::value> {
    // An untyped number goes as itself, which codegen promotes like C
    const auto known{a_.comptime_value(given)};
    if (known && types::is_comptime_numeric(a_.type_of(given).get_kind())) {
        return a_.constant(*known, a_.type_of(given));
    }
    return a_.as_runtime(TRY(a_.concrete(given, src)), src);
}

auto calls::pass_location(std::vector<gir::value>& values, usize fixed, const source& src)
    -> result<void> {
    const auto at{TRY(a_.as_runtime(TRY(entry{a_}.call_location(src)), src))};
    values.insert(values.begin() + static_cast<isize>(fixed), at);
    return {};
}

auto calls::call_with(instance&            target,
                      std::vector<operand> args,
                      const source&        src,
                      bool                 through_member) -> result<operand> {
    TRY(where{a_}.require_met(target, src));
    const auto env{std::exchange(a_.call_env_, stdx::none)};
    // A method's receiver comes before what the call lists, which is numbered from its own first
    const usize receiver{std::exchange(a_.receiver_first_, false) ? 1U : 0U};
    const auto  arg_index{
        [&](usize i) { return std::max<usize>(written_position(target, i) - receiver, 1); }};
    // What a method of `Option(T)` lets go of is for whoever called it to fix
    if (!target.made_at && !target.sealed && a_.comp_.is_prelude_source(*target.owner) &&
        target.scope && target.scope->in_call) {
        target.made_at.emplace(instance_use{.u = &a_.u_, .src = src, .by = a_.fn_, .within = {}});
    }
    if (!target.made_at && !target.called_at && !target.sealed && target.scope &&
        target.scope->creator && target.scope->creator->made_at) {
        target.called_at.emplace(instance_use{.u = &a_.u_, .src = src, .by = a_.fn_, .within = {}});
    }
    const auto written{std::exchange(a_.written_args_, {})};
    const auto as_written{
        [&](usize i) { return i < written.size() ? stdx::option<ref>{written[i]} : stdx::none; }};
    // A type that a pack passed on is only known where the pack is `comptime`
    const auto type_given{[&](usize i) -> result<ip::index> {
        if (const auto known{a_.comptime_value(args[i])}) { return *known; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPILE_TIME_ONLY_VALUE,
                               fmt::format("Argument {} is a type that isn't known here; a pack "
                                           "that holds types is written `comptime`",
                                           arg_index(i)));
    }};
    if (!written.empty() && !a_.comp_.ctx().must_release_types.empty()) {
        for (const auto slot : comp::entry{a_.comp_}.released_slots(target)) {
            if (const auto arg{as_written(slot)}) { a_.note_released_argument(*arg); }
        }
    }
    if (target.impl && target.impl->interface) {
        const auto name{target.owner->uir->string(target.owner->uir->decl_at(target.decl).name)};
        TRY(drops{a_}.check_direct_call(*target.impl->interface, name, src));
    }
    if (target.from_generic && a_.comp_.is_drop_function(*target.from_generic)) {
        const auto dropped{types::pointee_of(*target.params.front())};
        if (dropped) { a_.comp_.note_dropped_by(*dropped, target); }
    }
    // Working out the call's types may run type constructors, which don't take its place
    if (a_.calling_ && target.comptime_only) {
        a_.callees_.try_emplace(*a_.calling_, &target);
    } else if (a_.calling_) {
        a_.callees_.insert_or_assign(*a_.calling_, &target);
    }
    if (a_.gir_fn_ && !a_.is_comptime() && !target.comptime_only) {
        a_.runs_.emplace_back<body_reach::call>({.to = &target, .at = src});
        for (const auto& arg : args) {
            if (const auto given{arg.as_opt<function_ref>()}) {
                a_.runs_.emplace_back<body_reach::call>({.to = given->fn, .at = src});
            }
        }
    }
    if (target.env && a_.is_comptime()) { return a_.comp_.needs_runtime(a_.u_, src); }
    // A generator called at compile time is a frame whose body runs as it's resumed
    if (target.generator && a_.is_comptime()) {
        if (a_.only_types_) {
            return operand{gir::value{gir::local_id{}, *target.generator->type}};
        }
        TRY(a_.comp_.infer_return(target, a_.u_, src));
        std::vector<ip::index> values;
        values.reserve(args.size());
        for (usize i{0}; i < args.size(); ++i) {
            if (target.params[i]->get_kind() == types::type_kind::TYPE &&
                !target.bindings.empty()) {
                values.emplace_back(TRY(type_given(i)));
                continue;
            }
            const auto coerced{TRY(a_.coerce_to(args[i],
                                                *target.params[i],
                                                src,
                                                {.what      = use_site::kind::ARGUMENT,
                                                 .arg_index = arg_index(i),
                                                 .callee    = a_.comp_.callee_name(target),
                                                 .written   = as_written(i)}))};
            values.emplace_back(TRY(a_.require_comptime(coerced, src)));
        }
        const auto id{TRY(a_.comp_.make_frame(target, std::move(values), a_.u_, src))};
        return generators{a_}.comptime_frame_value(*target.generator, id);
    }
    TRY(a_.comp_.infer_return(target, a_.u_, src));
    // A C-variadic body reads its extra arguments through a runtime `va_list`
    const bool variadic{target.type->get_data().as<types::function>().is_variadic};
    if ((target.linkage == gir::linkage::EXTERN || variadic) && a_.is_comptime()) {
        return a_.comp_.needs_runtime(a_.u_, src);
    }

    // A return type or parameter holding types, like `Option(type)`, only exists at compile time
    const bool comptime_only{TRY(a_.comp_.settle_comptime_only(target, a_.u_, src))};
    if (comptime_only && variadic) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' takes C-variadic arguments, so it can only run at runtime, but its "
                        "signature has types that only exist at compile time",
                        a_.comp_.callee_name(target)));
    }

    // A call returning `type` always runs at compile time
    if (a_.is_comptime() || comptime_only) {
        auto value{[&] -> result<operand> {
            const auto             scope{a_.comptime_scope()};
            std::vector<ip::index> values;
            values.reserve(args.size());
            for (usize i{0}; i < args.size(); ++i) {
                if (target.params[i]->get_kind() == types::type_kind::TYPE &&
                    !target.bindings.empty()) {
                    values.emplace_back(TRY(type_given(i)));
                    continue;
                }

                const auto coerced{TRY(a_.coerce_to(args[i],
                                                    *target.params[i],
                                                    src,
                                                    {.what      = use_site::kind::ARGUMENT,
                                                     .arg_index = arg_index(i),
                                                     .callee    = a_.comp_.callee_name(target),
                                                     .written   = as_written(i)}))};
                values.emplace_back(TRY(a_.require_comptime(coerced, src)));
            }
            if (comp::entry{a_.comp_}.tracks_caller(target)) {
                values.emplace_back(
                    TRY(a_.require_comptime(TRY(entry{a_}.call_location(src)), src)));
            }

            const auto depth{a_.comp_.runtime_depth_scope(a_.absolute_runtime_depth())};
            return a_.comp_.call_comptime(a_.u_, src, target, std::move(values));
        }()};
        if (a_.is_comptime()) { return value; }
        return a_.at_comptime_boundary(std::move(value), src);
    }

    std::vector<gir::value> values;
    values.reserve(args.size());
    for (usize i{0}; i < args.size(); ++i) {
        if (i >= target.params.size()) {
            values.emplace_back(TRY(variadic_argument(args[i], src)));
            continue;
        }

        auto& param{*target.params[i]};

        // A type parameter's slot is left undefined, since the instance already knows it
        if (param.get_kind() == types::type_kind::TYPE && !target.bindings.empty()) {
            values.emplace_back(a_.constant(TRY(type_given(i)), param));
            continue;
        }

        const auto coerced{TRY(a_.coerce_to(args[i],
                                            param,
                                            src,
                                            {.what      = use_site::kind::ARGUMENT,
                                             .arg_index = arg_index(i),
                                             .callee    = a_.comp_.callee_name(target),
                                             .written   = as_written(i)}))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }

    TRY(a_.require_runtime(src));
    if (!target.comptime_env.empty()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_MUT_ADDRESS_OF,
                               "A closure made at compile time borrows compile-time memory, so "
                               "runtime code can't call it");
    }

    a_.comp_.request_body(target);

    // A generator's own body sees its output as the return type, but a call of it is a frame
    auto& ret{target.generator ? *target.generator->type : *target.return_type};

    if (comp::entry{a_.comp_}.tracks_caller(target)) {
        TRY(pass_location(values, target.params.size(), src));
    }

    // A local generic's instance takes the environment first
    if (target.env && env) {
        auto first{*env};
        first.type.emplace(*target.type->get_data().as<types::function>().params[0]);
        values.insert(values.begin(), first);
    }

    // Call a type's member function through its name as a constant
    auto&      callee_type{*TRY(a_.comp_.gir_type(target))};
    const auto result{
        through_member
            ? a_.builder_.emit_indirect_call(
                  a_.constant(a_.comp_.constants().intern(target.symbol, callee_type), callee_type),
                  std::move(values),
                  ret)
            : a_.builder_.emit_call(target.symbol, std::move(values), ret)};
    if (ret.get_kind() == types::type_kind::NORETURN) {
        a_.builder_.emit_unreachable();
        return a_.comp_.constants().intern(ip::undefined_value{}, ret);
    }
    if (!result) { return a_.void_value(); }
    return gir::value{*result, ret};
}

auto written_position(const instance& fn, usize slot) -> usize {
    // A compile-time parameter takes no slot, but still counts where the call is written
    usize seen{0};
    for (usize i{0}; i < fn.bindings.size(); ++i) {
        if (!fn.bindings[i].has_slot) { continue; }
        if (seen++ == slot) { return i + 1; }
    }
    return slot + 1;
}

namespace {

// Whether `musttail` can replace a call from `caller` to `callee`
[[nodiscard]] auto same_prototype(const types::function& caller, const types::function& callee)
    -> bool {
    if (caller.params.size() != callee.params.size() || caller.is_variadic != callee.is_variadic ||
        caller.conv != callee.conv ||
        !types::is_same_unqualified(caller.return_type, callee.return_type)) {
        return false;
    }

    for (usize i{0}; i < caller.params.size(); ++i) {
        if (!types::is_same_unqualified(*caller.params[i], *callee.params[i])) { return false; }
    }
    return true;
}

// Whether `call` is directly returned by the instruction after it in its segment
[[nodiscard]] auto is_returned(const gir::function& caller, const gir::instruction& call) -> bool {
    for (const auto& seg : caller.get_segments()) {
        const auto& instructions{seg->get_instructions()};
        const auto  at{std::ranges::find(instructions, &call)};
        if (at == instructions.end()) { continue; }
        if (std::next(at) == instructions.end()) { return false; }

        const auto& next{**std::next(at)};
        if (next.kind != gir::instruction_kind::RET) { return false; }
        if (next.operands.empty()) { return !call.result || !call.type; }
        const auto id{next.operands.front().data.as_opt<gir::local_id>()};
        return call.result && id && *id == *call.result;
    }

    return false;
}

} // namespace

auto comp::calls::check_call_modifiers() -> void {
    for (const auto& site : c_.modified_calls_) { check_call_modifier(site); }
}

auto comp::calls::check_call_modifier(const modified_call& site) -> void {
    const auto& call{*site.call};
    const auto  modifier{*call.call_modifier};
    const auto  callee{[&] -> stdx::option<gir::function&> {
        if (!call.callee_name) { return stdx::none; }
        for (const auto fn : c_.gir_.get_functions()) {
            if (fn->get_name() == *call.callee_name) { return *fn; }
        }
        return stdx::none;
    }()};
    const auto  fail{[&](std::string_view why) {
        DISCARD(c_.report(
            *site.owner,
            site.at,
            sema::error::IMPOSSIBLE_CALL_MODIFIER,
            fmt::format("'@call(.{}, ...)': {}", ast::call_modifier_name(modifier), why)));
    }};
    const auto  inlining{callee ? callee->get_attributes().inlining : stdx::none};

    switch (modifier) {
    case ast::call_modifier::NEVER_INLINE:
        if (inlining == ast::inline_mode::ALWAYS) { fail("the function is `@[inline(.always)]`"); }
        break;
    case ast::call_modifier::ALWAYS_INLINE:
        if (!callee) {
            fail("only a call that names its function can be inlined, not one through a value");
        } else if (callee->get_linkage() == gir::linkage::EXTERN) {
            fail("an `extern` function has no body here to inline");
        } else if (callee->get_attributes().naked) {
            fail("a `@[naked]` function can't be inlined");
        } else if (inlining == ast::inline_mode::NEVER) {
            fail("the function is `@[inline(.never)]`");
        }
        break;
    case ast::call_modifier::ALWAYS_TAIL: {
        if (!is_returned(*site.caller, call)) {
            fail("the call must be returned directly (`return @call(.always_tail, f, ...)`), with "
                 "no `defer` left to run after it");
            break;
        }

        const auto caller_sig{site.caller->get_type().get_data().as_opt<types::function>()};
        const auto callee_sig{callee ? callee->get_type().get_data().as_opt<types::function>()
                                     : stdx::none};
        if (caller_sig && callee_sig && !same_prototype(*caller_sig, *callee_sig)) {
            fail("a tail call needs the same parameters, result, and calling convention as the "
                 "function it returns from");
            break;
        }

        if (c_.ctx_.target_info.is_wasm()) {
            const auto cpu{target::resolve_target_cpu(c_.ctx_.target_opts)};
            if (!cpu || !std::ranges::contains(cpu->enabled, "tail_call")) {
                fail("WebAssembly makes tail calls only with the `tail_call` feature "
                     "(`--features +tail-call`)");
            }
        }
        break;
    }
    case ast::call_modifier::AUTO:
    case ast::call_modifier::NEVER_TAIL:
    case ast::call_modifier::COMPILE_TIME: break;
    }
}

} // namespace ghoti::sema::analysis
