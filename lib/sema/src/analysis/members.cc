#include "members.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/id.hh"
#include "bounded_bodies.hh"
#include "bounds.hh"
#include "callables.hh"
#include "calls.hh"
#include "decls.hh"
#include "default_args.hh"
#include "dyn.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "index.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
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
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

using modifier = ast::type_modifier::modifier;

// The closure a declaration's value yields, if its value is one
[[nodiscard]] auto yielded_closure(const module_t& m, const decl& d) -> stdx::option<inst_id> {
    const auto body{m.body(d.value_body)};
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    const auto yielded{as_inst(m.data_of(body.back()).un.operand)};
    if (!yielded || m.tag_of(*yielded) != tag::closure) { return stdx::none; }
    return yielded;
}

} // namespace

auto comp::members::member_context_of(nominal& n) -> member_context {
    return member_context{
        .captures      = n.captures,
        .pack_captures = n.pack_captures,
        .self_type     = *n.type,
        .symbol_prefix = n.symbol_prefix,
        .scope         = n,
        .bounds        = n.bounds,
    };
}

auto comp::members::member_symbol(const unit&           u,
                                  decl_id               decl,
                                  inst_id               func,
                                  const member_context& member) -> result<std::string> {
    if (!member.symbol.empty()) { return std::string{member.symbol}; }
    if (member.symbol_prefix.empty()) {
        return comp::decls{c_}.symbol_for(u, decl, u.uir->src_of(func), true);
    }
    return fmt::format("{}.{}", member.symbol_prefix, u.uir->string(u.uir->decl_at(decl).name));
}

auto comp::members::self_param_type(const member_context& member, modifier how)
    -> stdx::option<types::type&> {
    if (!member.self_type) { return stdx::none; }
    auto& self{*member.self_type};
    switch (how) {
    case modifier::VALUE:    return self;
    case modifier::REF:      return c_.ctx_.get_reference(types::mut::CONSTANT, self);
    case modifier::MUT_REF:  return c_.ctx_.get_reference(types::mut::MUTABLE, self);
    case modifier::PTR:      return c_.ctx_.get_pointer(types::mut::CONSTANT, self);
    case modifier::MUT_PTR:  return c_.ctx_.get_pointer(types::mut::MUTABLE, self);

    // `mut?` is one function whose `self` takes the mutability each call passes
    case modifier::POLY_REF: return c_.ctx_.get_reference(types::mut::POLY, self);
    case modifier::POLY_PTR: return c_.ctx_.get_pointer(types::mut::POLY, self);
    default:                 return stdx::none;
    }
}

auto analyzer::enter(nominal& n) -> void { enter(comp::members{comp_}.member_context_of(n)); }

auto analyzer::enter(const member_context& member) -> void {
    captures_      = member.captures;
    pack_captures_ = member.pack_captures;
    scope_         = member.scope;
    self_type_     = member.self_type;
    impl_          = member.impl;
    bounds_        = member.bounds;
    symbol_prefix_ = std::string{member.symbol_prefix};
    on_use_        = member.on_use;
}

auto analyzer::member_context_here() -> member_context {
    return member_context{
        .captures      = captures_,
        .pack_captures = pack_captures_,
        .self_type     = self_type_,
        .symbol_prefix = symbol_prefix_,
        .scope         = scope_,
        .impl          = impl_,
        .bounds        = bounds_,
    };
}

auto analyzer::analyze_capture(inst_id inst) -> result<operand> {
    const auto index{mod().data_of(inst).un.aux};
    if (index < env_values_.size() && env_values_[index]) { return *env_values_[index]; }

    // A pack captured only for its length is its elements' types
    for (const auto& [slot, values] : fn_ ? fn_->known_packs : decltype(fn_->known_packs){}) {
        if (slot != index) { continue; }
        std::vector<operand> elements;
        for (const auto value : values) { elements.emplace_back(value); }
        packs_.emplace_back(std::move(elements));
        return operand{pack_ref{static_cast<u32>(packs_.size() - 1)}};
    }
    // A pack a type captured is read as the pack again
    if (index < captures_.size() && std::ranges::contains(pack_captures_, index)) {
        const auto&          held{comp_.constants().value_at(captures_[index]).data};
        std::vector<operand> elements;
        for (const auto element : held.as<ip::aggregate_value>().elements) {
            elements.emplace_back(*element);
        }
        packs_.emplace_back(std::move(elements));
        return operand{pack_ref{static_cast<u32>(packs_.size() - 1)}};
    }
    if (fn_ && fn_->self_capture == index) {
        if (fn_->self_generic) { return generic_ref{&*fn_->self_generic}; }
        return function_ref{&*fn_};
    }
    // A runtime value captured is read only when the code runs
    if (index >= captures_.size()) { return comp_.needs_runtime(u_, src_of(inst)); }

    if (const auto g{comp_.known_generic(captures_[index])}) { return generic_ref{&*g}; }
    if (const auto m{comp::modules{comp_}.captured(captures_[index])}) {
        const auto node{src_of(inst).as_opt<ast::node_id>()};
        const auto written{node ? u_.source->ast.get_as_opt<ast::identifier_expr>(*node)
                                : stdx::none};
        return operand{module_ref{m->target, written ? written->name : m->name}};
    }
    return operand{captures_[index]};
}

auto analyzer::analyze_own_type(inst_id inst) -> result<operand> {
    const inst_id aggregate{mod().data_of(inst).un.aux};
    for (auto s{scope_}; s; s = s->enclosing) {
        if (s->inst == aggregate && s->owner.get() == &u_) { return interned_type(*s->type); }
    }

    // One that captures nothing outside a call has no instance to be scoped to
    const auto declared{comp_.existing_nominal(u_, aggregate)};
    ASSERT(declared, "a type is declared before its body is analyzed");
    return interned_type(*declared->type);
}

auto analyzer::analyze_closure(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    const bool  further{!declaring_ && declared_ && is_comptime()};
    // A probe in a declaration's value has no function for a closure in it to belong to
    if (!further && !declaring_) {
        // One in a top-level statement, as in a probe there, has nothing around it to capture from
        if (!fn_) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_CLOSURE_CAPTURE,
                                "A capture clause takes values from an enclosing function, which "
                                "a module-level function doesn't have");
        }
        return callables{*this}.local_closure(inst);
    }

    auto       rec{record(inst)};
    const auto func{as_inst(*rec.ref_field())};
    const auto count{rec.count()};
    auto       member{member_context_here()};
    member.captures.clear();
    member.pack_captures.clear();
    member.self_capture = stdx::none;
    for (u32 i{0}; i < count; ++i) {
        const auto value_ref{*rec.ref_field()};
        const auto by_ref{rec.u32_field() & flags::CAPTURE_BY_REF};
        rec.skip_str();
        // One bound in a block of the declaration's value may call itself by that name
        const auto named{as_inst(value_ref)};
        if (callables{*this}.names_itself(named) && callables{*this}.binder_of(inst) == named) {
            member.self_capture.emplace(i);
            member.captures.emplace_back(
                callables{*this}.capture_placeholder(builtin(types::type_kind::VOID_)));
            continue;
        }
        if (by_ref != 0) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_BINDING_KIND,
                                "A closure outside a function can capture only values known at "
                                "compile time, by value");
        }
        const auto value{TRY(resolve_value(value_ref, src))};

        // A pack is captured as an array of its values, as a type captures one
        if (const auto pack{value.as_opt<pack_ref>()}) {
            member.captures.emplace_back(TRY(pack_as_array(packs_[pack->index], src)));
            member.pack_captures.emplace_back(i);
            continue;
        }
        const auto index{TRY(callables{*this}.known_capture(value))};
        if (!index) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_BINDING_KIND,
                                "A closure outside a function can capture only values known at "
                                "compile time, by value");
        }

        member.captures.emplace_back(*index);
    }

    // Only the closure the declaration yields takes its name, one nested in its value is apart
    const bool nested{!further && yielded_closure(mod(), mod().decl_at(*declaring_)) !=
                                      stdx::option<inst_id>{inst}};
    if (nested) { declared_ = declaring_; }
    if (further || nested) { return declare_further_literal(*func, std::move(member)); }
    member.on_use = on_use_;
    return comp_.declare_function(u_, take_declaring(), *func, member);
}

auto analyzer::take_declaring() -> decl_id {
    declared_ = declaring_;
    return *std::exchange(declaring_, stdx::none);
}

auto analyzer::declare_further_literal(inst_id func, member_context member) -> result<operand> {
    const auto name{mod().string(mod().decl_at(*declared_).name)};
    member.symbol = comp_.lasting_name(fmt::format("{}.literal{}", name, std::to_underlying(func)));

    // Re-analyzing the value finds the declared literal or declares its own symbol/captures
    const auto base{member.symbol};
    for (usize again{1};; ++again) {
        const auto existing{comp_.function_named(member.symbol)};
        if (!existing) { break; }
        if (existing->func == func && existing->owner->index == u_.index &&
            existing->captures == member.captures) {
            return function_ref{&*existing};
        }
        member.symbol = comp_.lasting_name(fmt::format("{}_{}", base, again));
    }
    auto declared{TRY(comp_.declare_function(u_, *declared_, func, member))};
    if (const auto fn{declared.as_opt<function_ref>()}) { comp_.request_body(*fn->fn); }
    return declared;
}

auto analyzer::global_symbol(decl_id decl, const source& src) -> result<std::string> {
    if (!symbol_prefix_.empty()) {
        return fmt::format("{}.{}", symbol_prefix_, mod().string(mod().decl_at(decl).name));
    }

    return comp::decls{comp_}.symbol_for(u_, decl, src, false);
}

auto analyzer::check_receiver_writes(ast::type_modifier::modifier how,
                                     const types::type&           through,
                                     const source&                src) -> result<void> {
    const ast::type_modifier self{how};
    const bool               writes{self.is_mutable_ref() || self.is_mutable_ptr()};
    if (!writes || !through.is_constant()) { return {}; }
    return comp_.report(
        u_,
        src,
        sema::error::ASSIGNMENT_TO_CONST,
        fmt::format("this method writes its `self`, which a '{}' only reads; take "
                    "it as `{}` instead",
                    comp_.ctx().type_display_name(through),
                    through.get_kind() == types::type_kind::POINTER ? "^mut" : "&mut"));
}

auto analyzer::receiver_value(types::type& self_type, ref object_ref, const source& src)
    -> result<operand> {
    // A receiver named as a place or a mutable global is read from where it lives
    const auto object{TRY(resolve(object_ref, src))};
    const auto global{object.as_opt<global_ref>()};
    if (is_comptime() && (object.is<place>() || global)) { return comp_.needs_runtime(u_, src); }

    auto value{TRY([&] -> result<operand> {
        if (const auto p{object.as_opt<place>()}) { return operand{TRY(read(*p, src))}; }
        if (global) {
            TRY(require_runtime(src));
            const auto at{global_place(global->symbol, *global->type, true)};
            return operand{TRY(read(at, src))};
        }
        return resolve_value(object_ref, src);
    }())};

    // A pointer to the receiver is read through, as a field of it is
    while (!types::is_same_unqualified(type_of(value), self_type) &&
           type_of(value).get_data().is<types::pointer>()) {
        value = TRY(read_through_pointer(value, src));
    }
    return value;
}

auto analyzer::may_change(gsl::span<const inst_id> args) const -> bool {
    return std::ranges::any_of(args, [&](inst_id inst) {
        switch (mod().tag_of(inst)) {
        case tag::call:
        case tag::field_call:
        case tag::store:
        case tag::builtin:
        case tag::await_future: return true;
        default:
            // A type's own operator is a call
            if (uir::is_overloadable(mod().tag_of(inst))) { return true; }
            break;
        }
        bool nested{false};
        uir::each_operand(
            mod(), inst, [](ref) {}, [&](auto body) { nested = nested || may_change(body); });
        return nested;
    });
}

auto analyzer::arguments_of(gsl::span<const inst_id> before, stdx::option<inst_id> first)
    -> gsl::span<const inst_id> {
    // The first one written may lie in a body of its own, as the arms of an `if` do
    const auto at{first ? std::ranges::find_if(before, [&](inst_id inst) { return inst >= *first; })
                        : before.end()};
    return before.subspan(static_cast<usize>(at - before.begin()));
}

auto analyzer::note_receiver_reads(gsl::span<const inst_id> body) -> void {
    if (body.empty() || !read_bodies_.insert(body.front()).second) { return; }
    for (usize i{0}; i < body.size(); ++i) {
        if (mod().tag_of(body[i]) != tag::field_call) { continue; }
        auto rec{record(body[i])};
        rec.skip_ref().skip_str().skip_u32().skip_ref().skip_refs();
        DISCARD(rec.words_field());
        const auto args{arguments_of(body.first(i), rec.inst_field())};
        // A call among the arguments may start where they do
        if (may_change(args)) { receiver_reads_[args.front()].emplace_back(body[i]); }
    }
}

auto analyzer::read_receiver_first(inst_id call, inst_id first) -> void {
    early_receivers_.erase(call);
    auto        rec{record(call)};
    const auto  object_ref{*rec.ref_field()};
    const auto  name{rec.str_field()};
    const auto& src{src_of(call)};
    const auto  object_inst{as_inst(object_ref)};
    if (!object_inst || !values_.contains(*object_inst)) { return; }

    const auto object{resolve(object_ref, src)};
    // Compile time can't read what only the running program has
    if (!object || (is_comptime() && (object->is<place>() || object->is<global_ref>()))) { return; }
    const auto owner{receiver_type(*object)};
    // One that is handed on is taken by the call itself
    if (!owner || types::is_move_only(comp_.ctx().move_only_types, *owner)) { return; }

    // Whatever this can't tell is reported by the call
    const auto before{comp_.speculate()};
    const auto how{[&] -> result<stdx::option<modifier>> {
        const auto member{TRY([&] -> result<operand> {
            comp::impls impls{comp_};
            if (TRY(impls.has_own(u_, *owner, name))) { return member_of(*owner, name, src); }
            for (const auto applied : TRY(impls.impls_seen_from(u_, *owner, name))) {
                if (!applied->interface) { continue; }
                return interface_member_of(*owner, *applied->interface, name, src);
            }
            return stdx::err{stop::POISON};
        }())};
        if (const auto fn{member.as_opt<function_ref>()}) { return fn->fn->self_modifier; }
        const auto generic{member.as_opt<generic_ref>()};
        return generic ? self_modifier_of(*generic->fn->owner, generic->fn->func)
                       : stdx::option<modifier>{};
    }()};
    if (!how) { return comp_.abandon(before); }
    if (*how != modifier::VALUE) { return; }

    const auto value{[&] -> result<operand> {
        return read_through_reference(TRY(receiver_value(*owner, object_ref, src)), src);
    }()};
    if (!value || !types::is_same_unqualified(type_of(*value), *owner)) {
        return comp_.abandon(before);
    }
    early_receivers_.insert_or_assign(
        call, early_receiver{.value = *value, .first = first, .at_comptime = is_comptime()});
}

auto analyzer::receiver(modifier how, types::type& self_type, ref object_ref, const source& src)
    -> result<receiver_arg> {
    if (calling_) { receiver_uses_.insert_or_assign(*calling_, how); }
    if (how == modifier::VALUE) {
        // A local, or a field of one, is handed on to the method
        const bool outer{std::exchange(moving_, moving_ || !part_move_bar(object_ref))};
        note_moved(object_ref);
        const auto restore{gsl::finally([&] { moving_ = outer; })};

        const auto early{calling_ ? early_receivers_.find(*calling_) : early_receivers_.end()};
        if (early != early_receivers_.end() && early->second.at_comptime == is_comptime()) {
            return receiver_arg{.value = early->second.value, .mut = types::mut::CONSTANT};
        }
        return receiver_arg{.value = TRY(receiver_value(self_type, object_ref, src)),
                            .mut   = types::mut::CONSTANT};
    }

    // A pointer to a pointer to the receiver is read through to the one that points at it
    if (const auto inner{TRY(inner_pointer(object_ref, *types::pointee_of(self_type), src))}) {
        if (const auto memory{TRY(memory_target(*inner, src))}) {
            return receiver_arg{.value = memory_address(*memory, self_type),
                                .mut   = types::mut::MUTABLE};
        }
        const auto known{comptime_value(*inner)};
        const auto address{known
                               ? comp_.constants().value_at(*known).data.as_opt<ip::address_value>()
                               : stdx::none};
        if (address) {
            return receiver_arg{.value = comp_.constants().intern(*address, self_type),
                                .mut   = type_of(*inner).get_key().get_mut()};
        }
        if (const auto v{inner->as_opt<gir::value>()}) {
            TRY(check_not_null(gir::value{v->data, type_of(*inner)}, src));
            return receiver_arg{.value = gir::value{v->data, self_type},
                                .mut   = type_of(*inner).get_key().get_mut()};
        }
        return comp_.needs_runtime(u_, src);
    }

    // Compile-time memory is passed by its compile-time address, which the method writes through
    if (const auto memory{TRY(memory_receiver(object_ref, src))}) {
        return receiver_arg{.value = memory_address(*memory, self_type),
                            .mut   = types::mut::MUTABLE};
    }

    // A read-only method at compile time, or on a value holding types, takes a reference to it
    auto& pointee{*types::pointee_of(self_type)};
    if (!gir_fn_ || is_comptime() || holds_types(pointee) || types::only_at_comptime(pointee)) {
        const bool pointer{how == modifier::PTR || how == modifier::POLY_PTR};
        const bool reads_only{how == modifier::REF || how == modifier::POLY_REF || pointer};
        // An object in runtime storage needs the call to run at runtime
        const auto stored{TRY(resolve(object_ref, src))};
        if (stored.is<place>() || stored.is<global_ref>()) { return comp_.needs_runtime(u_, src); }

        const auto object{TRY(resolve_value(object_ref, src))};
        const auto known{comptime_value(object)};
        // A by-value parameter is a writable copy, moved into compile-time memory to write through
        const auto param{as_inst(object_ref)};
        if (!reads_only && known && is_comptime() && param && mod().tag_of(*param) == tag::param) {
            const auto copy{comp_.new_alloc({.type                = type_of(object),
                                             .contents            = {.whole = *known, .parts = {}},
                                             .frame               = frame_,
                                             .runtime_depth       = absolute_runtime_depth(),
                                             .keeps_comptime_type = false})};
            values_.insert_or_assign(*param, operand{copy});
            return receiver_arg{.value = memory_address(copy, self_type),
                                .mut   = types::mut::MUTABLE};
        }
        if (!reads_only && known) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_RVALUE_CAPTURE,
                                "Cannot call method requiring mutable 'self' on a temporary value");
        }
        if (!known) { return comp_.needs_runtime(u_, src); }

        auto& ref_type{pointer ? comp_.ctx().get_pointer(types::mut::CONSTANT, pointee)
                               : comp_.ctx().get_reference(types::mut::CONSTANT, pointee)};
        // A method of the pointer type itself refers to the pointer, not to what it points at
        const bool of_pointer{types::pointee_of(type_of(object)) &&
                              types::is_same_unqualified(pointee, type_of(object))};
        const auto held{of_pointer ? *known : TRY(comptime_referent(object, src)).value_or(*known)};
        return receiver_arg{.value = comp_.constants().intern(
                                ip::address_value{.symbol = {}, .pointee = {held}}, ref_type),
                            .mut = types::mut::CONSTANT};
    }
    TRY(require_runtime(src));

    // A pointer or reference value already is the address the method takes
    const auto object{TRY(resolve(object_ref, src))};
    const auto direct{[&] -> stdx::option<gir::value> {
        if (const auto v{object.as_opt<gir::value>()}) { return *v; }
        if (const auto s{object.as_opt<slot_value>()}) { return s->origin; }
        return stdx::none;
    }()};
    // except to a method of the pointer type itself, as an impl for `^T` writes, which takes the
    // pointer's own address
    const auto object_pointee{types::pointee_of(type_of(object))};
    const bool of_pointer{object_pointee && types::is_same_unqualified(
                                                *types::pointee_of(self_type), type_of(object))};
    if (direct && object_pointee && !of_pointer) {
        TRY(check_receiver_writes(how, type_of(object), src));
        // The method takes a reference, which a null pointer can't become
        TRY(check_not_null(gir::value{direct->data, type_of(object)}, src));
        return receiver_arg{.value = gir::value{direct->data, self_type},
                            .mut   = type_of(object).get_key().get_mut()};
    }

    const auto object_place{TRY(address_of(object_ref, src))};
    const auto base{of_pointer ? object_place : TRY(through_pointer(object_place, src, true))};

    // An object reached through a pointer or reference already has the address the method takes
    if (base.address.data != object_place.address.data) {
        if (!base.is_mutable && !base.poly) {
            TRY(check_receiver_writes(how, *object_place.pointee, src));
        }
        return receiver_arg{.value = gir::value{base.address.data, self_type},
                            .mut   = place_mutability(base, object_place)};
    }

    const bool wants_mut{how == modifier::MUT_REF || how == modifier::MUT_PTR};
    if (base.ranged && how != modifier::REF && how != modifier::PTR && how != modifier::VALUE) {
        return comp_.report(u_,
                            src,
                            sema::error::EXCLUDED_FIELD_ADDRESS,
                            fmt::format("cannot call a method that may write its 'self' on field "
                                        "'{}', which excludes some values; assign the field "
                                        "instead",
                                        base.ranged->name));
    }
    if (wants_mut && !base.is_mutable && !object.is<place>() && !object.is<slot_value>() &&
        !object.is<global_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_RVALUE_CAPTURE,
                            "Cannot call method requiring mutable 'self' on a temporary value");
    }
    if (wants_mut && !base.is_mutable) {
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            std::string{messages::MUTABLE_ADDRESS_OF_IMMUTABLE});
    }

    // Some bits of a packed struct, or a lane, have no address of their own
    if (base.packed || base.lane) {
        if (wants_mut) {
            return comp_.report(
                u_,
                src,
                base.packed ? sema::error::ILLEGAL_PACKED_FIELD_ADDRESS
                            : sema::error::ILLEGAL_VECTOR_LANE_ADDRESS,
                fmt::format("cannot call a method that writes its 'self' on {}; call it on a local "
                            "copy, then assign that back",
                            base.packed ? "a field of a 'packed struct'" : "a vector lane"));
        }
        const auto copy{spill(TRY(read(base, src)), *base.pointee, false)};
        if (calling_) { copied_receivers_.insert(*calling_); }
        return receiver_arg{
            .value = gir::value{builder_.emit_address_of(copy.address, self_type), self_type},
            .mut   = types::mut::CONSTANT,
        };
    }

    // A part of an object reached through a `mut?` reference is as mutable as that one
    const bool writes{how == modifier::MUT_REF || how == modifier::MUT_PTR ||
                      how == modifier::POLY_REF || how == modifier::POLY_PTR};
    return receiver_arg{
        .value           = gir::value{builder_.emit_address_of(base.address, self_type), self_type},
        .mut             = base.poly         ? types::mut::POLY
                           : base.is_mutable ? types::mut::MUTABLE
                                             : types::mut::CONSTANT,
        .writes_variable = writes && base.is_mutable && !base.indirect,
    };
}

auto analyzer::inner_pointer(ref object_ref, types::type& receiver, const source& src)
    -> result<stdx::option<operand>> {
    // Only a pointer to a pointer is read, a named one from where it lives
    const auto named{TRY(resolve(object_ref, src))};
    const auto held{[&] -> stdx::option<types::type&> {
        if (const auto p{named.as_opt<place>()}) { return *p->pointee; }
        if (const auto m{named.as_opt<comptime_place>()}) { return type_of(load_comptime(*m)); }
        return type_of(named);
    }()};
    const auto pointer{held ? held->get_data().as_opt<types::pointer>() : stdx::none};
    if (!pointer || !types::pointee_of(pointer->underlying) ||
        types::is_same_unqualified(pointer->underlying, receiver)) {
        return stdx::option<operand>{};
    }
    auto object{TRY([&] -> result<operand> {
        if (const auto p{named.as_opt<place>()}) {
            if (is_comptime()) { return comp_.needs_runtime(u_, src); }
            return operand{TRY(read(*p, src))};
        }
        if (const auto m{named.as_opt<comptime_place>()}) { return load_comptime(*m); }
        return resolve_value(object_ref, src);
    }())};
    bool peeled{false};
    while (true) {
        const auto outer{type_of(object).get_data().as_opt<types::pointer>()};
        if (!outer || !types::pointee_of(outer->underlying) ||
            types::is_same_unqualified(outer->underlying, receiver)) {
            break;
        }
        object = TRY(read_through_pointer(object, src));
        peeled = true;
    }
    return peeled ? stdx::option<operand>{object} : stdx::none;
}

auto analyzer::memory_receiver(ref object_ref, const source& src)
    -> result<stdx::option<comptime_place>> {
    const auto object{TRY(resolve(object_ref, src))};
    if (auto through{TRY(memory_target(object, src))}) { return through; }
    if (const auto p{object.as_opt<comptime_place>()}) { return *p; }
    return stdx::none;
}

auto analyzer::self_modifier_of(const unit& u, inst_id func) -> stdx::option<modifier> {
    const auto&   m{*u.uir};
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    if (params.empty()) { return stdx::none; }
    record_reader p{m, m.data_of(params.front()).pl.extra};
    p.skip_str().skip_body().skip_body();
    const auto param_flags{p.u32_field()};
    if ((param_flags & flags::PARAM_SELF) == 0) { return stdx::none; }
    return static_cast<modifier>(p.u32_field());
}

auto analyzer::receiver_type(const operand& object) -> stdx::option<types::type&> {
    // A module has names, and no methods an impl could give it
    if (object.is<module_ref>()) { return stdx::none; }
    auto& type{type_of(object)};
    if (const auto pointee{types::pointee_of(type)}) {
        if (comp_.nominal_of(*pointee)) { return *pointee; }
    }

    if (comp_.nominal_of(type)) { return type; }

    // A builtin type's methods come from the impls for it, through a pointer to it too
    const auto has_impls{[&](types::type& t) {
        const auto any{comp::impls{comp_}.has_impls(u_, t)};
        return any && *any;
    }};
    if (has_impls(type)) { return type; }
    if (const auto pointee{types::pointee_of(type)}; pointee && has_impls(*pointee)) {
        return *pointee;
    }

    // Through a pointer to a pointer too, as a field access reads through them
    for (auto deeper{types::pointee_of(type)}; deeper; deeper = types::pointee_of(*deeper)) {
        if (comp_.nominal_of(*deeper) || has_impls(*deeper)) { return *deeper; }
    }
    // Any other value still has what impls for every type give it, as `into` is
    if (!types::is_value_type(type.get_kind()) || is_untyped_literal(object)) { return stdx::none; }
    const auto open{comp::impls{comp_}.has_open_impls(u_, type)};
    return open && *open ? stdx::option<types::type&>{type} : stdx::none;
}

auto analyzer::interface_helper(types::type&               owner,
                                std::string_view           name,
                                usize                      written,
                                const instance&            called,
                                const source&              src,
                                stdx::option<types::type&> through)
    -> result<stdx::option<instance&>> {
    // Only an interface with such defaults has its impls asked whether they hold
    for (const auto wrapped : TRY(comp::impls{comp_}.impl_interfaces(owner))) {
        if (through && wrapped.get() != &*through) { continue; }
        const auto iface{comp_.nominal_of(*wrapped)};
        if (!iface) { continue; }
        const auto methods{comp::dyn{comp_}.interface_methods(*iface)};
        const auto method{std::ranges::find(methods, name, &interface_method::name)};
        if (method == methods.end() ||
            !fills_defaults(*iface->owner->uir, method->func, written + 1)) {
            continue;
        }
        for (const auto applied : TRY(comp_.impls_of(owner, *wrapped))) {
            if (!comp_.share_program(u_, *applied->entry->owner)) { continue; }
            // A type's own method doesn't take the defaults of another the interface has
            const auto meets{TRY(comp::impls{comp_}.impl_member(*applied, name, src))};
            const auto met{meets ? meets->as_opt<function_ref>() : stdx::none};
            if (!met || met->fn.get() != &called) { continue; }
            const auto helper{TRY(comp::default_args{comp_}.helper_of(
                *applied, *method, *met->fn, written + 1, u_, src))};
            if (helper) { return helper; }
        }
    }

    return stdx::option<instance&>{};
}

auto analyzer::interface_member_of(types::type&     owner,
                                   types::type&     iface,
                                   std::string_view name,
                                   const source&    src) -> result<operand> {
    if (const auto applied{TRY(comp::impls{comp_}.impl_for(owner, iface))}) {
        if (const auto member{TRY(comp::impls{comp_}.impl_member(*applied, name, src))}) {
            return *member;
        }
    }
    return comp_.report(u_,
                        src,
                        sema::error::NON_CALLABLE_EXPRESSION,
                        fmt::format("`{}` does not implement `{}`, so it has no `{}` from it",
                                    comp_.ctx().type_display_name(owner),
                                    comp_.ctx().type_display_name(iface),
                                    name));
}

auto analyzer::call_through_interface(types::type&         iface,
                                      inst_id              inst,
                                      std::string_view     name,
                                      gsl::span<const ref> args,
                                      gsl::span<const u32> pack_mask,
                                      const source&        src) -> result<operand> {
    // The receiver's own bits move out of the mask, which then counts the arguments after it
    std::vector<u32> rest_mask(pack_mask.begin(), pack_mask.end());
    for (usize w{0}; w < rest_mask.size(); ++w) {
        const auto carry{w + 1 < rest_mask.size() ? rest_mask[w + 1] & 1U : 0U};
        rest_mask[w] = (rest_mask[w] >> 1U) | (carry << 31U);
    }
    if (!pack_mask.empty() && (pack_mask.front() & 1U) != 0) {
        return comp_.report(u_,
                            src,
                            sema::error::PACK_USE_OUT_OF_POSITION,
                            "The receiver of an interface-qualified call is one value, not a "
                            "spread pack");
    }

    const auto object{TRY(resolve(args.front(), src))};
    const auto rest{args.subspan(1)};

    // Upcasts sub-interfaces to this interface's vtable first so shadowed names aren't called
    if (const auto erased{dyn_objects{*this}.dyn_interface(type_of(object))}) {
        const auto erased_n{comp_.nominal_of(*erased)};
        const auto path{&*erased == &iface || !erased_n
                            ? stdx::option<std::vector<usize>>{std::vector<usize>{}}
                            : comp::dyn{comp_}.interface_requirement_path(*erased_n, iface)};
        if (path) {
            const auto viewed{
                path->empty() ? object : TRY(dyn_objects{*this}.upcast_dyn(object, *path, src))};
            if (const auto through_vtable{
                    TRY(dyn_objects{*this}.call_dyn(inst, viewed, name, rest, src))}) {
                return *through_vtable;
            }
        }
    }
    if (const auto through_bounds{
            TRY(bounded_bodies{*this}.call_stand_in(object, name, rest, src, iface))}) {
        return *through_bounds;
    }
    const auto owner{receiver_type(object)};
    if (!owner) {
        return comp_.report(u_,
                            src,
                            sema::error::NON_CALLABLE_EXPRESSION,
                            fmt::format("`{}` does not implement `{}`",
                                        comp_.ctx().type_display_name(type_of(object)),
                                        comp_.ctx().type_display_name(iface)));
    }
    return call_method(*owner, args.front(), name, rest, rest_mask, src, iface);
}

auto analyzer::has_direct_member(types::type& owner, std::string_view name) -> result<bool> {
    if (comp::impls{comp_}.declares(owner, name)) { return true; }
    for (const auto applied : TRY(comp::impls{comp_}.impls_seen_from(u_, owner, name))) {
        if (applied->interface) {
            if (const auto iface{comp_.nominal_of(*applied->interface)};
                iface && std::ranges::contains(comp::dyn{comp_}.interface_methods(*iface),
                                               name,
                                               &interface_method::name)) {
                return true;
            }
        }
        if (comp::impls::written_in(*applied->entry, name)) { return true; }
    }
    return false;
}

auto analyzer::call_by_result(inst_id inst, types::type& wanted, const source& src, bool unwrapped)
    -> result<operand> {
    auto       rec{record(inst)};
    const auto object_ref{*rec.ref_field()};
    const auto name{rec.str_field()};
    rec.skip_u32();
    DISCARD(rec.ref_field());
    const auto  args{rec.refs_field()};
    const auto  pack_mask{rec.words_field()};
    const auto& call_src{src_of(inst)};
    const auto  object{TRY(resolve(object_ref, call_src))};
    // `T.name(args)` waits as `x.name(args)` does, with no receiver of its own
    const auto known{comptime_value(object)};
    const bool on_type{known && comp_.constants().is_type(*known)};
    const auto owner{on_type ? stdx::option<types::type&>{comp_.constants().type_at(*known)}
                             : receiver_type(object)};
    ASSERT(owner, "a call waits for its result type only with a receiver type");
    const auto outer{std::exchange(calling_, inst)};
    const auto restore{gsl::finally([&] { calling_ = outer; })};

    // Whether what a method returns is what the call has to give
    const std::function<result<bool>(types::type&)> gives{
        [&](types::type& returned) -> result<bool> {
            if (!unwrapped) { return types::is_same_unqualified(returned, wanted); }
            const auto output{TRY(unwrap{*this}.output_of(returned, call_src))};
            return output && types::is_same_unqualified(*output, wanted);
        }};
    const method_sets       sets{*this};
    method_sets::iface_list found;
    const auto              set{TRY([&] -> analysis::result<stdx::option<method_set>> {
        if (on_type) {
            const auto member{TRY(bounds{*this}.member_of(*owner, name, call_src))};
            return member.as_opt<method_set>().transform([](const auto& s) { return s; });
        }
        const auto bounded{TRY(bounds{*this}.receiver_of(object, name, call_src))};
        if (bounded && bounded->among) { return bounded->among; }
        return sets.of(*owner, name, call_src);
    }())};
    if (set) { found = TRY(sets.returning(*set, args, pack_mask, !on_type, gives, call_src)); }
    for (const auto applied :
         TRY(comp::impls{comp_}.impls_by_result(u_, *owner, name, wanted, gives, call_src))) {
        const gsl::not_null iface{applied->interface.raw()};
        if (!std::ranges::contains(found, iface)) { found.emplace_back(iface); }
    }
    // An impl the result fixes still has to take the arguments, and as well as any other does
    found = TRY(
        sets.taking(sets.among(*owner, name, found, false), args, pack_mask, !on_type, call_src));
    // A program's own interface comes before one the prelude gives every type
    const auto from_prelude{[&](const auto iface) {
        const auto n{comp_.nominal_of(*iface)};
        return n && comp_.is_prelude_source(*n->owner);
    }};
    if (!std::ranges::all_of(found, from_prelude)) { std::erase_if(found, from_prelude); }

    const auto& ctx{comp_.ctx()};
    if (found.empty()) {
        return comp_.report(u_,
                            call_src,
                            sema::error::NON_CALLABLE_EXPRESSION,
                            fmt::format("No impl gives '{}' a `{}` that returns {}'{}'",
                                        ctx.type_display_name(*owner),
                                        name,
                                        unwrapped ? "what unwraps to " : "",
                                        ctx.type_display_name(wanted)));
    }
    if (found.size() > 1) {
        return comp_.report(u_,
                            call_src,
                            sema::error::AMBIGUOUS_METHOD,
                            fmt::format("`{}` returning '{}' comes from both `{}` and `{}`; name "
                                        "the one meant",
                                        name,
                                        ctx.type_display_name(wanted),
                                        ctx.type_display_name(*found[0]),
                                        ctx.type_display_name(*found[1])));
    }
    DISCARD(src);
    if (on_type) {
        const auto method{TRY(interface_member_of(*owner, *found.front(), name, call_src))};
        return calls{*this}.call_expanding(method, args, pack_mask, call_src, call_src);
    }
    return call_method(*owner, object_ref, name, args, pack_mask, call_src, *found.front());
}

auto analyzer::call_dispatched(generic_fn& g, std::vector<call_arg> args, const source& src)
    -> result<operand> {
    auto& iface{*g.dispatch};
    if (args.empty()) {
        return comp_.report(u_,
                            src,
                            sema::error::ARITY_MISMATCH,
                            fmt::format("`{}` takes its receiver as its first argument", g.name));
    }

    // A bounded check over a stand-in has no impl to choose yet
    const auto& given{type_of(args.front().value)};
    const auto  behind{types::pointee_of(given)};
    if (given.get_kind() == types::type_kind::STAND_IN ||
        (behind && behind->get_kind() == types::type_kind::STAND_IN)) {
        return stdx::err{stop::POISON};
    }

    const auto owner{receiver_type(args.front().value)};
    if (!owner) {
        return comp_.report(u_,
                            src,
                            sema::error::NON_CALLABLE_EXPRESSION,
                            fmt::format("`{}` does not implement `{}`",
                                        comp_.ctx().type_display_name(given),
                                        comp_.ctx().type_display_name(iface)));
    }
    const auto member{TRY(interface_member_of(*owner, iface, g.dispatch_name, src))};
    if (const auto generic{member.as_opt<generic_ref>()}) {
        receiver_first_ = true;
        return call_generic(*generic->fn, std::move(args), src, src);
    }

    const auto fn{member.as_opt<function_ref>()};
    if (!fn) { return not_a_method(*owner, g.dispatch_name, src); }
    auto&      method{*fn->fn};
    const bool variadic{method.type->get_data().as<types::function>().is_variadic};
    if (args.size() != method.params.size() && (!variadic || args.size() < method.params.size())) {
        return comp_.report(u_,
                            src,
                            sema::error::ARITY_MISMATCH,
                            wrong_count(counted_arguments(method), args.size() - 1));
    }
    std::vector<operand> values;
    for (usize i{0}; i < args.size(); ++i) {
        if (i >= method.params.size()) {
            values.emplace_back(args[i].value);
            continue;
        }
        const use_site site{
            .what = use_site::kind::ARGUMENT, .arg_index = i, .callee = comp_.callee_name(method)};
        values.emplace_back(TRY(coerce_to(args[i].value, *method.params[i], src, site)));
    }
    return calls{*this}.call_with(method, std::move(values), src, false);
}

auto analyzer::call_method(types::type&               owner,
                           ref                        object_ref,
                           std::string_view           name,
                           gsl::span<const ref>       args,
                           gsl::span<const u32>       pack_mask,
                           const source&              src,
                           stdx::option<types::type&> through) -> result<operand> {
    const auto before{comp_.reported().size()};
    auto       result{call_found_method(owner, object_ref, name, args, pack_mask, src, through)};
    if (!result) { bounds{*this}.explain_shared_name(owner, name, before, src, through); }
    return result;
}

auto analyzer::call_found_method(types::type&               owner,
                                 ref                        object_ref,
                                 std::string_view           name,
                                 gsl::span<const ref>       args,
                                 gsl::span<const u32>       pack_mask,
                                 const source&              src,
                                 stdx::option<types::type&> through) -> result<operand> {
    const auto member{through ? TRY(interface_member_of(owner, *through, name, src))
                              : TRY(member_of(owner, name, src))};
    // The interface's method is found at the call, as a member `member_of` reaches is
    if (const auto method{through ? member.as_opt<function_ref>() : stdx::none}) {
        lsp_index{*this}.note_method(src, *method->fn);
        lsp_index{*this}.note_resolved_member(src, member);
    }
    if (!member.is<generic_ref>() && !member.is<function_ref>()) {
        return comp_.report(
            u_,
            src,
            sema::error::NON_CALLABLE_EXPRESSION,
            fmt::format("'{}.{}' is not a function", comp_.ctx().type_display_name(owner), name));
    }

    // `rest...` spreads a pack's values, read once the receiver is
    const bool expands{std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })};
    const auto spread{[&] -> result<std::vector<call_arg>> {
        if (expands) { return calls{*this}.expanded_args(args, pack_mask, src); }
        std::vector<call_arg> values;
        for (const auto arg : args) {
            values.emplace_back(call_arg{.value = TRY(resolve_value(arg, src)), .written = arg});
        }
        return values;
    }};
    if (const auto generic{member.as_opt<generic_ref>()}) {
        auto& g{*generic->fn};
        // Noted before an instance is made, which a check over stand-ins never does
        lsp_index{*this}.note_method(src, *g.owner, g.func, g.decl);
        const auto how{self_modifier_of(*g.owner, g.func)};
        const auto self{how ? comp::members{comp_}.self_param_type({.self_type = g.self_type}, *how)
                            : stdx::option<types::type&>{}};
        if (!self) { return not_a_method(owner, name, src); }

        std::vector<call_arg> values;
        const auto            self_arg{TRY(receiver(*how, *self, object_ref, src))};
        report_receiver_writes(self_arg);
        values.emplace_back(call_arg{.value = self_arg.value});
        for (auto& arg : TRY(spread())) { values.emplace_back(std::move(arg)); }

        receiver_first_ = true;
        auto result{TRY([&] -> analysis::result<operand> {
            if (!TRY(memory_place(values.front().value, src)) || is_comptime()) {
                return call_generic(g, std::move(values), src, src);
            }

            const auto scope{comptime_scope()};
            return call_generic(g, std::move(values), src, src);
        }())};

        // A `mut?` method's result takes the mutability of the object it was called on
        if (*how != modifier::POLY_REF && *how != modifier::POLY_PTR) { return result; }
        if (const auto cast{result.as_opt<cast_ref>()}; cast && cast->waiting) {
            waiting_calls_[*cast->waiting].receiver_mut = self_arg.mut;
            return result;
        }
        return resolve_poly_result(result, self_arg.mut, src);
    }

    const auto fn{member.as_opt<function_ref>()};
    if (!fn || !fn->fn->self_modifier) { return not_a_method(owner, name, src); }

    // A spread pack's values are counted before the method is chosen
    stdx::option<std::vector<call_arg>> given;
    if (expands) { given.emplace(TRY(spread())); }
    const auto count{given ? given->size() : args.size()};

    // A call that leaves off defaults which run code goes to a helper made for it
    auto* chosen{fn->fn.get()};
    auto  defaults{count + 1 < chosen->params.size()
                       ? TRY(calls{*this}.literal_defaults(*chosen, count + 1))
                       : std::vector<operand>{}};
    if (count + 1 + defaults.size() < chosen->params.size()) {
        if (const auto helper{
                TRY(comp::default_args{comp_}.helper_for(*chosen, count + 1, u_, src))}) {
            chosen = helper.raw();
        }
    }

    // An impl's method takes its defaults from the interface
    if (count + 1 + defaults.size() < chosen->params.size()) {
        if (const auto other{TRY(interface_helper(owner, name, count, *chosen, src, through))}) {
            chosen = &*other;
        }
    }

    auto&      method{*chosen};
    const auto listed{count + 1 + defaults.size()};
    const bool variadic{method.type->get_data().as<types::function>().is_variadic};
    if (listed != method.params.size() && (!variadic || listed < method.params.size())) {
        return comp_.report(
            u_, src, sema::error::ARITY_MISMATCH, wrong_count(counted_arguments(method), count));
    }

    const auto self{TRY(receiver(*method.self_modifier, *method.params.front(), object_ref, src))};
    report_receiver_writes(self);
    std::vector<operand> values;
    values.reserve(method.params.size());
    values.emplace_back(self.value);
    if (given) {
        for (auto& arg : *given) { values.emplace_back(std::move(arg.value)); }
    } else {
        for (usize i{0}; i < args.size(); ++i) {
            if (i + 1 >= method.params.size()) {
                values.emplace_back(TRY(resolve_value(args[i], src)));
                continue;
            }
            const use_site site{.what      = use_site::kind::ARGUMENT,
                                .arg_index = i + 1,
                                .callee    = comp_.callee_name(method)};
            values.emplace_back(
                TRY(calls{*this}.argument_for(*method.params[i + 1], args[i], site, src)));
        }
    }

    std::ranges::move(defaults, std::back_inserter(values));

    // A spread's values were written as one argument, which stands for none of them
    std::vector<ref> written;
    if (!given) {
        written.emplace_back(object_ref);
        written.insert(written.end(), args.begin(), args.end());
    }

    // A method given compile-time memory runs at compile time, where alone it may write it
    auto result{TRY([&] -> analysis::result<operand> {
        receiver_first_ = true;
        written_args_   = written;
        if (!TRY(memory_place(self.value, src)) || is_comptime()) {
            return calls{*this}.call_with(method, std::move(values), src, false);
        }

        const auto scope{comptime_scope()};
        return calls{*this}.call_with(method, std::move(values), src, false);
    }())};

    // A `mut?` method's result takes the mutability of the object it was called on
    const auto how{*method.self_modifier};
    if (how != modifier::POLY_REF && how != modifier::POLY_PTR) { return result; }
    const auto mut{views_read_only(method, owner) ? types::mut::CONSTANT : self.mut};
    return resolve_poly_result(result, mut, src);
}

auto analyzer::views_read_only(const instance& method, const types::type& receiver) const -> bool {
    return receiver.get_kind() == types::type_kind::SLICE && receiver.is_constant() &&
           method.impl && comp_.is_prelude_source(*method.owner);
}

auto analyzer::report_receiver_writes(const receiver_arg& self) -> void {
    if (!self.writes_variable || !calling_) { return; }
    for (const auto& d : mod().receiver_writes_of(*calling_)) { comp_.report_lowered(u_, d); }
}

auto analyzer::resolve_poly_result(const operand&                   called,
                                   types::mut::mutability_modifiers mut,
                                   const source&                    src) -> result<operand> {
    // A compile-time result is interned again as the resolved type
    if (const auto index{called.as_opt<ip::index>()}) {
        // Folding inside a poly mutability function stays poly
        const auto poly_param{[](const auto& t) { return holds_poly(*t); }};
        if (fn_ && std::ranges::any_of(fn_->params, poly_param)) { return called; }
        auto& pool{comp_.constants()};
        if (pool.is_type(*index)) { return called; }
        const auto from{pool.value_at(*index).type};
        if (!from) { return called; }
        auto& to{*TRY(with_mutability(*from, mut, src))};
        if (&to == &*from) { return called; }

        // Each field's value is interned again as the resolved field's type too
        const auto retype{
            [&](this const auto& self, ip::index at, types::type& as) -> result<ip::index> {
                // Copied out, since interning may move the pool's values
                auto       data{pool.value_at(at).data};
                const auto had{pool.value_at(at).type};
                if (had && &*had == &as) { return at; }
                if (comp_.nominal_of(as)) { TRY(comp_.require_fields(u_, src, as)); }
                if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
                    if (const auto st{as.get_data().as_opt<types::struct_t>()};
                        st && st->fields.size() == agg->elements.size()) {
                        for (usize i{0}; i < agg->elements.size(); ++i) {
                            if (agg->elements[i] && st->fields[i]) {
                                agg->elements[i] = TRY(self(*agg->elements[i], *st->fields[i]));
                            }
                        }
                    }
                } else if (const auto un{data.as_opt<ip::union_value>()}) {
                    const auto ut{as.get_data().as_opt<types::union_t>()};
                    const auto names{ut ? ut->field_names : gsl::span<const std::string_view>{}};
                    const auto at_name{std::ranges::find(names, un->active_field)};
                    if (at_name != names.end() && un->payload.size() == 1) {
                        const auto field{ut->fields[static_cast<usize>(at_name - names.begin())]};
                        if (field) { un->payload.front() = TRY(self(un->payload.front(), *field)); }
                    }
                }
                return pool.intern(std::move(data), as);
            }};
        return operand{TRY(retype(*index, to))};
    }

    const auto value{called.as_opt<gir::value>()};
    if (!value || !value->type) { return called; }
    auto& from{*value->type};
    auto& to{*TRY(with_mutability(from, mut, src))};
    if (&to == &from) { return called; }

    // A pointer or slice keeps its bits, but another instance of a type is another LLVM type
    const bool same_repr{types::pointee_of(to) || to.get_kind() == types::type_kind::SLICE};
    if (same_repr || !gir_fn_ || !value->data.is<gir::local_id>()) {
        return gir::value{value->data, to};
    }

    // Laid out alike, it's read back from memory as the resolved instance
    const auto slot{spill(*value, from, false)};
    return gir::value{builder_.emit_load(slot.address, to), to};
}

auto analyzer::place_mutability(const place& base, const place& object)
    -> types::mut::mutability_modifiers {
    // Reached through a `mut?` pointer or reference, the object keeps that mutability
    if (object.pointee->is_poly() || base.poly) { return types::mut::POLY; }
    return base.is_mutable ? types::mut::MUTABLE : types::mut::CONSTANT;
}

auto analyzer::with_mutability(types::type&                     type,
                               types::mut::mutability_modifiers mut,
                               const source&                    src,
                               u32 depth) -> result<gsl::not_null<types::type*>> {
    // Called on a `mut?` object, the result stays `mut?`
    constexpr u32 DEPTH_LIMIT{8};
    if ((mut & types::mut::POLY) == types::mut::POLY || depth > DEPTH_LIMIT) { return &type; }

    auto&       ctx{comp_.ctx()};
    const auto& data{type.get_data()};
    const auto  own{type.is_poly() ? mut : type.get_key().get_mut()};
    if (const auto pointee{types::pointee_of(type)}) {
        auto& inner{*TRY(with_mutability(*pointee, mut, src, depth + 1))};
        if (!type.is_poly() && &inner == pointee.get()) { return &type; }
        if (const auto ptr{data.as_opt<types::pointer>()}) {
            return &ctx.get_pointer_like(*ptr, own, inner, ptr->alignment);
        }
        return &ctx.get_reference(own, inner);
    }

    if (const auto slice{data.as_opt<types::slice>()}) {
        auto& inner{*TRY(with_mutability(slice->underlying, mut, src, depth + 1))};
        if (!type.is_poly() && &inner == &slice->underlying) { return &type; }
        return &ctx.get_slice(own, slice->null_terminated, inner, slice->alignment);
    }

    if (const auto array{data.as_opt<types::array>()}) {
        auto& inner{*TRY(with_mutability(array->underlying, mut, src, depth + 1))};
        if (&inner == &array->underlying) { return &type; }
        return &ctx.get_array(type.get_key().get_mut(), array->null_terminated, array->len, inner);
    }

    // A tuple or anonymous struct is the one with each element resolved the same way
    if (const auto st{types::structural_of(type)}) {
        std::vector<gsl::not_null<types::type*>> fields;
        bool                                     changed{false};
        for (const auto field : st->fields) {
            auto& resolved{*TRY(with_mutability(*field, mut, src, depth + 1))};
            changed = changed || &resolved != &*field;
            fields.emplace_back(&resolved);
        }
        if (!changed) { return &type; }
        if (st->is_tuple) { return &ctx.get_tuple(fields, st->is_c_abi); }
        return &ctx.get_anonymous_struct(st->field_names, fields);
    }

    // A ctor instance is made again from its arguments, each resolved the same way
    const auto n{comp_.nominal_of(type)};
    if (!n || !n->creator || !n->creator->from_generic) { return &type; }
    const auto&           creator{*n->creator};
    std::vector<call_arg> args;
    bool                  changed{false};
    const auto            add{[&](ip::index value) -> result<void> {
        if (!comp_.constants().is_type(value)) {
            args.emplace_back(call_arg{.value = operand{value}});
            return {};
        }
        auto& bound{comp_.constants().type_at(value)};
        auto& resolved{*TRY(with_mutability(bound, mut, src, depth + 1))};
        changed = changed || &resolved != &bound;
        args.emplace_back(call_arg{.value = operand{resolved.get_ip_index()}});
        return {};
    }};
    for (const auto& b : creator.bindings) {
        if (b.pack_size) {
            for (const auto value : b.pack_values) { TRY(add(value)); }
        } else if (b.value) {
            TRY(add(*b.value));
        } else {
            return &type;
        }
    }
    if (!changed) { return &type; }

    const auto made{
        TRY(call_generic(*creator.from_generic, std::move(args), src, src, stdx::none))};
    const auto value{comptime_value(made)};
    if (!value || !comp_.constants().is_type(*value)) { return &type; }
    return &comp_.constants().type_at(*value);
}

} // namespace ghoti::sema::analysis
