#include "generics.hh"

#include <algorithm>
#include <bit>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "bounded_bodies.hh"
#include "bounds.hh"
#include "calls.hh"
#include "conformance.hh"
#include "default_args.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "generators.hh"
#include "gir/const_value.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "init.hh"
#include "left_out.hh"
#include "markers.hh"
#include "members.hh"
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
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/string_utils.hh"
#include "syntax/builtins.hh"
#include "syntax/token_type.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/names.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

// How many `comptime` defaults may be evaluated for calls of one another
constexpr usize MAX_DEFAULT_DEPTH{64};

// How many calls may each be made to read a parameter's type of the one before
constexpr usize MAX_BINDING_DEPTH{64};

// How many instances of itself a generic may make for each level of the recursion limit
constexpr usize SELF_MADE_PER_DEPTH{16};
constexpr u64   CTOR_PATTERN_MARKER{0x63746f725f706174}; // a `Ctor(auto)` pattern's key

// Whether a type written this way makes every call bind the parameter anew
[[nodiscard]] auto is_generic_type(stdx::option<well_known> w) noexcept -> bool {
    return w == well_known::auto_type || w == well_known::type_type ||
           w == well_known::comptime_int_type || w == well_known::comptime_float_type;
}

// Whether a parameter's type is an array whose length or element is one of the template's
// parameters, which a monomorph's symbol spells `type` when an untyped literal fills it
[[nodiscard]] auto sized_by_param(const module_t&          m,
                                  gsl::span<const inst_id> type_body,
                                  gsl::span<const inst_id> params) -> bool {
    if (type_body.empty() || m.tag_of(type_body.back()) != tag::yield) { return false; }
    const auto array{as_inst(m.data_of(type_body.back()).un.operand)};
    if (!array || m.tag_of(*array) != tag::array_type) { return false; }
    record_reader rec{m, m.data_of(*array).pl.extra};
    const auto    len{rec.ref_field().and_then(as_inst)};
    const auto    elem{as_inst(*rec.ref_field())};
    return (len && std::ranges::contains(params, *len)) ||
           (elem && std::ranges::contains(params, *elem));
}

// What a pointer, reference or slice holds, which an `auto` pattern matches against
[[nodiscard]] auto element_of(const types::type& t) -> stdx::option<types::type&> {
    if (const auto slice{t.get_data().as_opt<types::slice>()}) { return slice->underlying; }

    return types::pointee_of(t);
}

// The part of `given` a parameter's `auto` stands for, behind the pointers its type writes
[[nodiscard]] auto auto_part(const types::type& declared, types::type& given) -> types::type& {
    const auto* want{&declared};
    auto*       have{&given};
    while (want->get_kind() != types::type_kind::AUTO) {
        const auto inner{element_of(*want)};
        const auto behind{element_of(*have)};
        if (!inner || !behind) { break; }
        want = inner.raw();
        have = behind.raw();
    }
    return *have;
}

// Whether a parameter's type is an `impl Fn(...)` bound, which binds the callable passed
[[nodiscard]] auto is_impl_fn(const module_t& m, gsl::span<const inst_id> body) -> bool {
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return false; }
    const auto inst{as_inst(m.data_of(body.back()).un.operand)};
    if (!inst || m.tag_of(*inst) != tag::fn_type) { return false; }
    record_reader rec{m, m.data_of(*inst).pl.extra};
    rec.skip_refs();
    const auto names{rec.count()};
    for (u32 i{0}; i < names; ++i) { rec.skip_str(); }
    rec.skip_ref().skip_u32();
    return (rec.u32_field() & flags::IMPL_FN) != 0;
}

// Whether a type spells `auto` in any part of it
[[nodiscard]] auto holds_auto(const types::type& t) -> bool {
    return comp::generics::holds_auto(t);
}

// The type an `auto` pattern takes from an argument's type, none when they don't fit
[[nodiscard]] auto match_auto(compilation& comp, types::type& declared, types::type& given)
    -> stdx::option<types::type&> {
    // `Ctor(auto, ...)` takes an instance of the ctor, whole
    if (const auto pattern{declared.get_data().as_opt<types::ctor_pattern>()}) {
        if (!comp::generics{comp}.fits_ctor_pattern(*pattern, given)) { return stdx::none; }
        return given;
    }
    if (declared.get_kind() == types::type_kind::AUTO) { return given; }
    auto& ctx{comp.ctx()};
    if (!holds_auto(declared)) { return declared; }

    // `[n]auto` takes the argument's element type, its length still checked by the coercion
    const auto given_array{given.get_data().as_opt<types::array>()};
    const auto count{[](const types::element_count& want, const types::element_count& have) {
        return want.is_any() ? have : want;
    }};
    if (const auto arr{declared.get_data().as_opt<types::array>()}) {
        if (!given_array) { return stdx::none; }
        const auto elem{match_auto(comp, arr->underlying, given_array->underlying)};
        if (!elem) { return stdx::none; }
        return ctx.get_array(declared.get_key().get_mut(),
                             arr->null_terminated,
                             count(arr->len, given_array->len),
                             *elem);
    }
    if (const auto vec{declared.get_data().as_opt<types::vector>()}) {
        const auto given_vec{types::vector_of(given)};
        if (!given_vec) { return stdx::none; }
        const auto lane{match_auto(comp, vec->underlying, given_vec->underlying)};
        if (!lane) { return stdx::none; }
        return ctx.get_vector(
            declared.get_key().get_mut(), count(vec->len, given_vec->len), ctx.as_lane(*lane));
    }

    // A tuple and a function match part by part
    if (const auto tuple{types::tuple_of(declared)}) {
        const auto given_tuple{types::tuple_of(given)};
        if (!given_tuple || given_tuple->fields.size() != tuple->fields.size() ||
            given_tuple->is_c_abi != tuple->is_c_abi) {
            return stdx::none;
        }
        std::vector<gsl::not_null<types::type*>> parts;
        for (usize i{0}; i < tuple->fields.size(); ++i) {
            const auto part{match_auto(comp, tuple->type_at(i), given_tuple->type_at(i))};
            if (!part) { return stdx::none; }
            parts.emplace_back(part.raw());
        }
        return ctx.get_tuple(parts, tuple->is_c_abi);
    }
    if (const auto fn{declared.get_data().as_opt<types::function>()}) {
        const auto closure{given.get_data().as_opt<types::closure_t>()};
        const auto given_fn{
            (closure ? closure->signature : given).get_data().as_opt<types::function>()};
        if (!given_fn || given_fn->params.size() != fn->params.size() ||
            given_fn->is_variadic != fn->is_variadic) {
            return stdx::none;
        }
        const auto params{ctx.pool.get_many_unsafe(fn->params.size())};
        for (usize i{0}; i < fn->params.size(); ++i) {
            const auto param{match_auto(comp, *fn->params[i], *given_fn->params[i])};
            if (!param) { return stdx::none; }
            params[i] = param.raw();
        }
        const auto returned{match_auto(comp, fn->return_type, given_fn->return_type)};
        if (!returned) { return stdx::none; }
        return ctx.get_function(params, *returned, fn->is_variadic, fn->conv, fn->erased);
    }

    // `mut?` takes the argument's own mutability, any other modifier keeps the declared one
    const auto mut{declared.is_poly() ? given.get_key().get_mut() : declared.get_key().get_mut()};
    auto&      leaf{*element_of(declared)};
    if (const auto slice{declared.get_data().as_opt<types::slice>()}) {
        // A slice takes an array or a reference to one, as `[]T` does
        const auto behind{types::pointee_of(given)};
        const auto array{given_array ? given_array
                         : behind    ? behind->get_data().as_opt<types::array>()
                                     : stdx::none};
        // A reference to a slice reads through to it, as it does for a `[]T` parameter
        const auto through{given.get_kind() == types::type_kind::REFERENCE ? behind : stdx::none};
        const bool reads_through{through && !given_array && !array &&
                                 through->get_kind() == types::type_kind::SLICE};
        const auto given_slice{
            (reads_through ? *through : given).get_data().as_opt<types::slice>()};
        auto* held{given_slice ? &given_slice->underlying : array ? &array->underlying : nullptr};
        if (!held) { return stdx::none; }
        const auto elem{match_auto(comp, leaf, *held)};
        if (!elem) { return stdx::none; }

        // Only `[:0]auto` asks for a sentinel, which a plain slice doesn't have
        const bool given_sentinel{given_slice ? given_slice->null_terminated
                                              : array->null_terminated};
        if (slice->null_terminated && !given_sentinel) { return stdx::none; }
        // `mut?` takes the slice's own mutability, not the reference's
        const auto slice_mut{reads_through && declared.is_poly() ? through->get_key().get_mut()
                                                                 : mut};
        return ctx.get_slice(slice_mut, slice->null_terminated, *elem, slice->alignment);
    }

    const auto given_leaf{element_of(given)};
    if (!given_leaf || given.get_kind() != declared.get_kind()) { return stdx::none; }
    const auto inner{match_auto(comp, leaf, *given_leaf)};
    if (!inner) { return stdx::none; }
    if (const auto ptr{declared.get_data().as_opt<types::pointer>()}) {
        return ctx.get_pointer_like(*ptr, mut, *inner, ptr->alignment);
    }
    return ctx.get_reference(mut, *inner);
}

// An `auto` pattern with `element` for its `auto`, none for a `Ctor(auto)`
[[nodiscard]] auto fill_auto(context& ctx, types::type& pattern, types::type& element)
    -> stdx::option<types::type&> {
    const auto& data{pattern.get_data()};
    if (data.is<types::ctor_pattern>()) { return stdx::none; }
    if (pattern.get_kind() == types::type_kind::AUTO) { return element; }

    const auto leaf{element_of(pattern)};
    if (!leaf) { return stdx::none; }
    const auto inner{fill_auto(ctx, *leaf, element)};
    if (!inner) { return stdx::none; }

    // A body written for `mut?` holds for either, so the check takes the one allowing more
    const auto mut{pattern.is_poly() ? types::mut::MUTABLE : pattern.get_key().get_mut()};
    if (const auto arr{data.as_opt<types::array>()}) {
        if (arr->len.is_any()) { return stdx::none; }
        return ctx.get_array(mut, arr->null_terminated, arr->len, *inner);
    }
    if (const auto slice{data.as_opt<types::slice>()}) {
        return ctx.get_slice(mut, slice->null_terminated, *inner, slice->alignment);
    }
    if (const auto ptr{data.as_opt<types::pointer>()}) {
        return ctx.get_pointer_like(*ptr, mut, *inner, ptr->alignment);
    }
    return ctx.get_reference(mut, *inner);
}

// A view's own qualifiers, which its key holds rather than its element's
[[nodiscard]] auto mut_prefix(const types::type& view) -> std::string_view {
    if (view.is_poly()) { return "polymut_"; }
    if (view.is_volatile()) { return view.is_constant() ? "vol_" : "mut_vol_"; }
    return view.is_constant() ? "" : "mut_";
}

} // namespace

auto frame_kind_of(const module_t& m, inst_id func) -> stdx::option<frame_kind> {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32();
    const auto bits{rec.u32_field()};
    const bool async_fn{(bits & flags::ASYNC) != 0};
    const bool generator{(bits & flags::GENERATOR) != 0};
    if (async_fn && generator) { return frame_kind::STREAM; }
    if (async_fn) { return frame_kind::ASYNC; }
    if (generator) { return frame_kind::GEN; }
    return stdx::none;
}

auto is_variadic(const module_t& m, inst_id func) -> bool {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32();
    return (rec.u32_field() & flags::VARIADIC) != 0;
}

auto impl_bounds_of(record_reader& rec) -> std::vector<impl_bound> {
    std::vector<impl_bound> bounds;
    const auto              count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto param{rec.u32_field()};
        const auto interfaces{rec.refs_field()};
        bounds.emplace_back<impl_bound>({param, {interfaces.begin(), interfaces.end()}});
    }

    return bounds;
}

auto written_type(const module_t& m, gsl::span<const inst_id> body) -> stdx::option<well_known> {
    if (body.size() != 1 || m.tag_of(body.front()) != tag::yield) { return stdx::none; }
    return as_well_known(m.data_of(body.front()).un.operand);
}

namespace {

// Whether `at` spells `auto`, behind views or as an argument of a type constructor's call
[[nodiscard]] auto spells_auto(const module_t& m, ref at) -> bool {
    while (const auto inst{as_inst(at)}) {
        const auto    t{m.tag_of(*inst)};
        record_reader rec{m, m.data_of(*inst).pl.extra};
        if (t == tag::call || t == tag::field_call) {
            rec.skip_ref();
            if (t == tag::call) {
                rec.skip_ref();
            } else {
                rec.skip_str().skip_u32().skip_ref();
            }
            const auto args{rec.refs_field()};
            return std::ranges::any_of(args, [&](ref arg) { return spells_auto(m, arg); });
        }
        const auto any_spells{[&](gsl::span<const ref> parts) {
            return std::ranges::any_of(parts, [&](ref part) { return spells_auto(m, part); });
        }};
        if (t == tag::tuple_type) { return any_spells(rec.refs_field()); }
        if (t == tag::builtin) {
            const auto which{static_cast<syntax::builtin_t>(rec.u32_field())};
            return which == syntax::builtin_t::VECTOR && any_spells(rec.refs_field());
        }
        if (t == tag::fn_type) {
            const auto params{rec.refs_field()};
            for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_str(); }
            const auto ret{*rec.ref_field()};
            rec.skip_u32();
            // An `impl Fn(...)` has its own way to take what it is given
            return (rec.u32_field() & flags::IMPL_FN) == 0 &&
                   (any_spells(params) || spells_auto(m, ret));
        }
        // `^auto` among a constructor's arguments is written as an address is
        if (t != tag::ptr_type && t != tag::ref_type && t != tag::ref_of && t != tag::address_of &&
            t != tag::slice_type && t != tag::array_type && t != tag::ptr_type_aligned &&
            t != tag::slice_type_aligned) {
            return false;
        }

        if (t == tag::array_type) {
            if (const auto len{rec.ref_field()}; len && spells_auto(m, *len)) { return true; }
        }
        at = *rec.ref_field();
    }

    return as_well_known(at) == well_known::auto_type;
}

} // namespace

auto is_auto_pattern(const module_t& m, gsl::span<const inst_id> body) -> bool {
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return false; }
    return spells_auto(m, m.data_of(body.back()).un.operand);
}

auto instance_key_hash::operator()(const instance_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.fn.get()))};
    for (const auto arg : key.args) { h.combine(std::to_underlying(arg)); }
    return h.finalize();
}

auto comp::generics::holds_auto(const types::type& t) -> bool {
    if (t.get_kind() == types::type_kind::AUTO) { return true; }
    // A generic function's own type is one type, whatever its calls make of its parameters
    if (t.is_generic_value()) { return false; }
    const auto& data{t.get_data()};
    if (const auto arr{data.as_opt<types::array>()}) {
        return arr->len.is_any() || holds_auto(arr->underlying);
    }
    if (const auto vec{data.as_opt<types::vector>()}) {
        return vec->len.is_any() || holds_auto(vec->underlying);
    }
    if (const auto tuple{types::tuple_of(t)}) {
        return std::ranges::any_of(tuple->fields,
                                   [](const auto& f) { return f && holds_auto(*f); });
    }
    if (const auto fn{data.as_opt<types::function>()}) {
        return holds_auto(fn->return_type) ||
               std::ranges::any_of(fn->params, [](const auto& p) { return holds_auto(*p); });
    }
    const auto leaf{element_of(t)};
    return leaf && holds_auto(*leaf);
}

auto comp::generics::is_generic(const unit& u, inst_id func) -> bool {
    const auto&   m{*u.uir};
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    DISCARD(ret);
    rec.skip_body().skip_u32().skip_u32().skip_body();
    if (rec.count() != 0) { return true; }
    return std::ranges::any_of(params, [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str();
        const auto type_body{p.body_field()};
        p.skip_body();
        const auto param_flags{p.u32_field()};
        return (param_flags & (flags::PARAM_COMPTIME | flags::PARAM_PACK)) != 0 ||
               is_generic_type(written_type(m, type_body)) || is_auto_pattern(m, type_body) ||
               is_impl_fn(m, type_body);
    });
}

auto comp::generics::declare_generic(const unit&           u,
                                     decl_id               decl,
                                     inst_id               func,
                                     const member_context& member) -> result<operand> {
    const auto& d{u.uir->decl_at(decl)};

    // A template's instances are numbered apart from a same-named template's, never qualified
    const bool in_instance{member.scope && member.scope->in_call && member.symbol.empty() &&
                           member.symbol_prefix == member.scope->symbol_prefix};
    const bool unprefixed{in_instance || (member.symbol.empty() && member.symbol_prefix.empty())};
    auto       name{unprefixed ? std::string{u.uir->string(d.name)}
                               : TRY(comp::members{c_}.member_symbol(u, decl, func, member))};

    // An `impl` block's generic member is named after the type it implements
    const bool in_impl{d.owner && u.uir->tag_of(*d.owner) == tag::impl_decl && member.self_type};
    const auto enclosing{in_instance    ? stdx::option<types::type&>{*member.scope->type}
                         : in_impl      ? stdx::option<types::type&>{*member.self_type}
                         : member.scope ? stdx::option<types::type&>{*member.scope->type}
                                        : stdx::none};
    // Interfaces bound together share one namespace, so two may not declare one associated item
    {
        const auto&   m{*u.uir};
        record_reader rec{m, m.data_of(func).pl.extra};
        const auto    params{params_of(m, rec.body_field())};
        rec.skip_body().skip_body().skip_u32().skip_u32().skip_body();
        analyzer sig{c_, u};
        sig.enter(member);
        for (const auto& bound : impl_bounds_of(rec)) {
            if (bound.param >= params.size()) { continue; }
            // Each interface the bound names is an instruction of the parameter list
            std::vector<std::string_view> seen;
            for (const auto interface_ref : bound.interfaces) {
                const auto named{as_inst(interface_ref)};
                if (!named) { continue; }
                const auto before{c_.speculate()};
                const auto value{sig.analyze_one(*named)};
                c_.abandon(before);
                const auto index{value ? sig.comptime_value(*value) : stdx::none};
                const auto n{
                    index && c_.constants().is_type(*index)
                        ? c_.nominal_of(types::bound_interface(c_.constants().type_at(*index)))
                        : stdx::none};
                // A bound names an interface, or a callable for `impl Fn(...)`
                const auto kind{
                    index && c_.constants().is_type(*index)
                        ? stdx::option<types::type_kind>{c_.constants().type_at(*index).get_kind()}
                        : stdx::none};
                if (kind && !types::is_bound_kind(*kind) && *kind != types::type_kind::FUNCTION) {
                    return c_.report(
                        u,
                        m.src_of(*named),
                        sema::error::TYPE_MISMATCH,
                        fmt::format("an `impl` parameter bound must name an interface; "
                                    "found `{}`",
                                    c_.ctx().type_display_name(c_.constants().type_at(*index))));
                }
                if (!n || !types::is_bound_kind(*kind) || bound.interfaces.size() < 2) { continue; }
                for (const bool types : {true, false}) {
                    for (const auto& item : associated_items(*n->owner->uir, n->inst, types)) {
                        if (!std::ranges::contains(seen, item.name)) {
                            seen.emplace_back(item.name);
                            continue;
                        }
                        return c_.report(u,
                                         m.src_of(func),
                                         sema::error::CONFLICTING_ASSOC,
                                         fmt::format("interfaces in this `impl (...)` bound both "
                                                     "declare an associated item `{}`; split the "
                                                     "parameter or use a sub-interface",
                                                     item.name));
                    }
                }
            }
        }
    }

    auto& fn{*c_.generics_.emplace_back(c_.arena_.make<generic_fn>(generic_fn{
        .owner         = c_.units_[u.index],
        .decl          = decl,
        .func          = func,
        .name          = std::move(name),
        .weak          = d.has(decl_flags::WEAK),
        .captures      = member.captures,
        .pack_captures = member.pack_captures,
        .self_type     = member.self_type,
        .scope         = member.scope,
        .impl          = member.impl,
        .bounds        = member.bounds,
        .enclosing     = enclosing,
    }))};
    fn.self_capture = member.self_capture;
    return generic_ref{&fn};
}

auto comp::generics::mangle_type(const types::type& t) -> std::string {
    const auto& data{t.get_data()};
    switch (t.get_kind()) {
    case types::type_kind::STRUCT:
    case types::type_kind::UNION:
    case types::type_kind::ENUM:
    case types::type_kind::OPAQUE:
    case types::type_kind::INTERFACE: {
        // A tuple is spelled by its elements, wherever it was written
        if (const auto tuple{types::tuple_of(t)}) {
            std::string spelled{
                fmt::format("tup{}{}", tuple->fields.size(), tuple->is_c_abi ? "x" : "")};
            for (const auto element : tuple->fields) {
                spelled += fmt::format("_{}", mangle_type(*element));
            }
            return spelled;
        }

        // An anonymous struct is spelled by its fields and their types
        if (const auto anon{types::anonymous_struct_of(t)}) {
            std::string spelled{fmt::format("anon{}", anon->fields.size())};
            for (usize i{0}; i < anon->fields.size(); ++i) {
                spelled +=
                    fmt::format("_{}.{}", anon->field_names[i], mangle_type(anon->type_at(i)));
            }
            return spelled;
        }

        const auto kind_name{types::type_kind_display_name(t)};
        const auto n{c_.nominal_of(t)};
        if (!n) { return std::string{kind_name}; }

        // A ctor instance's type is named for the call that made it
        if (n->in_call) {
            return fmt::format(
                "{}${}_{}", kind_name, n->symbol_prefix, std::to_underlying(n->inst));
        }

        // Instruction ids repeat across modules, so a nominal is numbered by its declaration
        return fmt::format("{}{}", kind_name, c_.nominal_number(t));
    }
    case types::type_kind::CLOSURE: {
        // A closure is spelled by which one it is and its signature
        const auto body{c_.closure_body(t)};
        const auto g{c_.closure_generic(t)};
        const auto id{body && body->env ? body->env->id : g && g->env ? g->env->id : 0};
        return fmt::format("closure{}_{}", id, mangle_type(data.as<types::closure_t>().signature));
    }
    case types::type_kind::FUNCTION: {
        // A capturing generic's value is spelled by which generic it is
        if (const auto g{c_.closure_generic(t)}; g && t.is_generic_value()) {
            return fmt::format("gfn{}", c_.value_id_of(*g));
        }

        // The convention is part of the type, so `extern fn` and a ghoti function differ
        const auto& fn{data.as<types::function>()};
        const auto  conv{fn.conv == ast::calling_convention::AUTO
                             ? std::string_view{}
                             : ast::calling_convention_name(fn.conv)};
        return fmt::format(
            "{}{}_{}__{}",
            fn.erased ? "fn" : "xfn",
            conv,
            fmt::join(fn.params | std::views::transform([&](auto p) { return mangle_type(*p); }),
                      "_"),
            mangle_type(fn.return_type));
    }
    case types::type_kind::ARRAY: {
        const auto& arr{data.as<types::array>()};
        return fmt::format("array{}{}_{}{}",
                           arr.len.symbol(),
                           arr.null_terminated ? "z" : "",
                           mut_prefix(t),
                           mangle_type(arr.underlying));
    }
    case types::type_kind::VECTOR: {
        const auto& vec{data.as<types::vector>()};
        return fmt::format("vector{}_{}", vec.len.symbol(), mangle_type(vec.underlying));
    }
    case types::type_kind::SLICE: {
        const auto& sl{data.as<types::slice>()};
        return fmt::format("slice{}{}_{}{}",
                           sl.null_terminated ? "z" : "",
                           sl.alignment ? fmt::format("a{}", *sl.alignment) : "",
                           mut_prefix(t),
                           mangle_type(sl.underlying));
    }
    case types::type_kind::POINTER: {
        const auto& p{data.as<types::pointer>()};
        return fmt::format("{}_{}{}{}",
                           p.to_fn_slot ? "slot" : "ptr",
                           p.alignment ? fmt::format("a{}_", *p.alignment) : "",
                           mut_prefix(t),
                           mangle_type(p.underlying));
    }
    case types::type_kind::REFERENCE: {
        const auto& r{data.as<types::reference>()};
        return fmt::format("ref_{}{}", mut_prefix(t), mangle_type(r.underlying));
    }
    case types::type_kind::STAND_IN: return fmt::format("standin{}", data.as<types::stand_in>().id);
    case types::type_kind::DYN:      {
        // A `dyn I` is spelled by its interface and the associated types it binds
        const auto& dyn{data.as<types::dyn_t>()};
        std::string spelled{fmt::format("dyn_{}", mangle_type(dyn.interface))};
        for (const auto bound : dyn.assoc_bindings) {
            spelled += fmt::format("_{}", mangle_type(*bound));
        }
        return spelled;
    }
    case types::type_kind::FRAME: return fmt::format("frame{}", data.as<types::frame_t>().id);
    case types::type_kind::BOUND: {
        const auto& bound{data.as<types::bound_t>()};
        std::string spelled{fmt::format("bound_{}", mangle_type(bound.interface))};
        for (usize i{0}; i < bound.names.size(); ++i) {
            spelled += fmt::format("_{}_{}", bound.names[i], mangle_type(*bound.types[i]));
        }
        return spelled;
    }
    default: return std::string{types::type_kind_display_name(t)};
    }
}

auto comp::generics::versioned_name(const generic_fn& g) -> std::string {
    // Every instance of a type declares the same template, written once
    auto&      owners{c_.generic_versions_[g.name]};
    const auto written{std::pair{g.owner->index, g.func}};
    const auto found{std::ranges::find(owners, written)};
    const auto index{static_cast<usize>(found - owners.begin())};
    if (found == owners.end()) { owners.emplace_back(written); }
    return index == 0 ? g.name : fmt::format("{}_v{}", g.name, index + 1);
}

auto analyzer::settle_inferred(const operand& value, const source& src) -> result<void> {
    const auto item{value.as_opt<function_ref>()};
    // A function named in its own body is still being read, and keeps the type it has so far
    if (!item || item->fn.get() == fn_.raw() || comp_.body_analyzed(*item->fn)) { return {}; }
    return comp_.infer_return(*item->fn, u_, src);
}

namespace {

// How deep the types a generic calls itself with may nest, where each call makes a longer one
constexpr usize MAX_GROWN_TYPE{64};

// Whether `type` nests references, tuples and lists more than `depth` deep
[[nodiscard]] auto nests_past(const types::type& type, usize depth) -> bool {
    if (depth == 0) { return true; }
    const auto& data{type.get_data()};
    if (const auto pointee{types::pointee_of(type)}) { return nests_past(*pointee, depth - 1); }
    if (const auto s{data.as_opt<types::slice>()}) { return nests_past(s->underlying, depth - 1); }
    if (const auto a{data.as_opt<types::array>()}) { return nests_past(a->underlying, depth - 1); }
    if (const auto tuple{types::tuple_of(type)}) {
        return std::ranges::any_of(tuple->fields, [&](const auto& field) {
            return field && nests_past(*field, depth - 1);
        });
    }
    return false;
}

} // namespace

auto analyzer::note_made_at(generic_fn& g, instance& made, const source& src) -> result<void> {
    if (!made.made_at) {
        made.made_at.emplace(instance_use{
            .u   = &u_,
            .src = src,
            .by  = fn_.transform([](instance& f) -> const instance& { return f; }),
            .within =
                fn_ ? stdx::none : scope_.transform([](nominal& n) -> const nominal& { return n; }),
        });
        made.made_depth = fn_ ? fn_->made_depth + 1 : 0;

        // Multi-way recursion explodes combinatorially before depth limits, so cap instances
        const bool self_made{fn_ && fn_->from_generic && &*fn_->from_generic == &g};
        if (self_made &&
            ++comp_.growth_of(g).self_made > comp_.limits().recursion * SELF_MADE_PER_DEPTH &&
            !comp_.speculating()) {
            comp_.growth_of(g).runaway = true;
            made.depth_reported        = true;
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                                fmt::format("'{}' made more than {} instances of itself; give the "
                                            "recursion an end that doesn't make a new instance, "
                                            "or raise the limit with `@setEvalRecursionLimit`",
                                            made.source_name,
                                            comp_.limits().recursion * SELF_MADE_PER_DEPTH));
        }
    }

    // Unbounded instantiation (like `f(n)` calling `f(n + 1)`) never halts if reused at limit
    const bool grown{made.made_depth > MAX_GROWN_TYPE &&
                     std::ranges::any_of(made.params, [](const auto param) {
                         return nests_past(*param, MAX_GROWN_TYPE);
                     })};
    if (grown || made.made_depth > comp_.limits().recursion) {
        if (made.depth_reported) { return stdx::err{stop::POISON}; }
        const bool reporting{!comp_.speculating()};
        if (!made.sealed) { made.depth_reported = reporting; }
        comp_.growth_of(g).runaway |= reporting;
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                            fmt::format("'{}' is instantiated through a chain of more than {} "
                                        "instances, each made by the last; give the recursion "
                                        "an end that doesn't make a new instance",
                                        made.source_name,
                                        grown ? MAX_GROWN_TYPE : comp_.limits().recursion));
    }
    return {};
}

auto comp::generics::instance_for(generic_fn& g, generic_binding binding)
    -> result<gsl::not_null<instance*>> {
    if (const auto found{c_.instances_by_key_.find(binding.key)};
        found != c_.instances_by_key_.end()) {
        return found->second;
    }

    // A `gen fn` or `async fn` instance makes a frame for what its binding yields or returns
    stdx::option<generator_info&> gen;
    if (const auto kind{frame_kind_of(*g.owner->uir, g.func)}) {
        analyzer   sig{c_, *g.owner};
        const auto name{g.owner->uir->string(g.owner->uir->decl_at(g.decl).name)};
        gen = *TRY(comp::generators{c_}.make_generator(
            sig, *g.owner, name, *binding.return_type, *kind, g.owner->uir->src_of(g.func)));
    }
    auto&      ret{gen ? *gen->type : *binding.return_type};
    const auto span{c_.ctx_.pool.get_many_unsafe(binding.slots.size())};
    for (usize i{0}; i < binding.slots.size(); ++i) { span[i] = binding.slots[i]; }
    auto& fn_type{c_.ctx_.get_function(span, ret, false, conv_of(*g.owner->uir, g.func), false)};

    auto symbol{fmt::format("{}__{}{}",
                            versioned_name(g),
                            fmt::join(binding.mangled_params, "_"),
                            fmt::join(binding.comptime_suffixes, ""))};
    if (g.enclosing) { symbol += fmt::format("_in_{}", mangle_type(*g.enclosing)); }
    symbol += g.suffix;

    // Bindings that mangle alike share one instance, such as `&T` and `&mut T` for a `&mut? auto`
    if (const auto same{c_.instances_by_symbol_.find(symbol)};
        same != c_.instances_by_symbol_.end()) {
        c_.instances_by_key_.emplace(std::move(binding.key), same->second);
        return same->second;
    }

    auto& fn{*c_.instances_.emplace_back(c_.arena_.make<instance>(instance{
        .owner       = g.owner,
        .decl        = g.decl,
        .func        = g.func,
        .symbol      = std::move(symbol),
        .type        = &fn_type,
        .params      = std::move(binding.slots),
        .return_type = &ret,
        .linkage     = gir::linkage::INTERNAL,
        .weak        = g.weak,
        .queued      = false,
        .comptime_only =
            ret.get_kind() == types::type_kind::TYPE || types::is_comptime_numeric(ret.get_kind()),
        .bindings      = std::move(binding.bindings),
        .infers_return = binding.infers_return,
        // The scope names it where it's reported, so the source name is the bare one
        .source_name   = g.scope && g.local_name.empty()
                             ? std::string{g.owner->uir->string(g.owner->uir->decl_at(g.decl).name)}
                             : generic_source_name(g),
        .captures      = g.captures,
        .pack_captures = g.pack_captures,
        .self_type     = g.self_type,
        .self_modifier = binding.self_modifier,
        // Its type's members read that type's own bindings, as a plain method's do
        .scope     = g.scope,
        .impl      = g.impl,
        .bounds    = c_.bounds_within(g.bounds, std::move(binding.bounds)),
        .generator = gen,
    }))};
    if (gen) { comp::generators{c_}.settle_on_demand(fn); }

    fn.comptime_env = g.comptime_env;
    fn.env_frame    = g.env_frame;
    fn.from_generic.emplace(g);
    if (g.self_capture) {
        fn.self_capture = g.self_capture;
        fn.self_generic.emplace(g);
    }

    // A local generic's instances take the environment its binding holds first
    if (g.env) {
        fn.env.emplace(*g.env);
        fn.type = &c_.with_environment(fn_type, *g.env->type);
    }

    c_.instances_by_key_.emplace(std::move(binding.key), &fn);
    c_.instances_by_symbol_.emplace(fn.symbol, &fn);

    // Its body is emitted once a runtime call needs it, not for calls run at compile time
    return &fn;
}

auto analyzer::fitted_int_type(ip::index value) -> types::type& {
    const auto big{int_of(comp_.constants(), value)};
    auto&      ctx{comp_.ctx()};
    if (!big || big->fits(32, true)) { return ctx.get_int(32, true); }
    for (const auto [bits, is_signed] : {std::pair<u16, bool>{64, true},
                                         std::pair<u16, bool>{64, false},
                                         std::pair<u16, bool>{128, true},
                                         std::pair<u16, bool>{128, false}}) {
        if (big->fits(bits, is_signed)) { return ctx.get_int(bits, is_signed); }
    }

    return ctx.get_int(32, true);
}

auto analyzer::inferred_type(const operand& arg) -> types::type& {
    // A generic function is a value of its own type
    if (const auto g{arg.as_opt<generic_ref>()}) {
        if (const auto value_type{comp_.generic_value_type(*g->fn)}) { return **value_type; }
    }

    // An `@intFromBool` of a `bool` with no target falls back on `u1`
    if (const auto cast{arg.as_opt<cast_ref>()}; cast && mod().tag_of(cast->inst) == tag::builtin) {
        auto       rec{record(cast->inst)};
        const auto which{static_cast<syntax::builtin_t>(rec.u32_field())};
        const auto from{as_inst(rec.refs_field().front())};
        const auto found{from ? values_.find(*from) : values_.end()};
        if (which == syntax::builtin_t::INT_FROM_BOOL && found != values_.end() &&
            type_of(found->second).get_kind() == types::type_kind::BOOL) {
            return comp_.ctx().get_int(1, false);
        }
    }

    auto& type{type_of(arg)};
    if (type.get_kind() == types::type_kind::COMPTIME_INT) {
        if (const auto value{comptime_value(arg)}) { return fitted_int_type(*value); }
    }

    if (types::is_comptime_numeric(type.get_kind())) { return comp_.ctx().default_concrete(type); }
    return type;
}

auto analyzer::default_of(analyzer& sig, gsl::span<const inst_id> fallback, const source& src)
    -> result<operand> {
    // One that leaves itself off the call it makes never ends
    if (comp_.default_depth() >= MAX_DEFAULT_DEPTH) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                            "This default makes a call that leaves the same default off, without "
                            "end");
    }
    ++comp_.default_depth();
    const auto left{gsl::finally([&] { --comp_.default_depth(); })};
    return sig.eval_comptime(fallback);
}

auto analyzer::promised_default(const promised_method&   promised,
                                const generic_fn&        g,
                                gsl::span<const operand> before,
                                const source&            src) -> result<operand> {
    // It is read where the interface writes it, for the type that implements that
    const auto&   m{*promised.iface->owner->uir};
    record_reader rec{m, m.data_of(promised.method.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    if (before.size() >= params.size()) { return stdx::err{stop::POISON}; }
    auto member{comp::impls{comp_}.impl_context(*g.impl)};
    if (const auto closure{promised.method.closure}) {
        auto read{TRY(comp::dyn{comp_}.method_captures(
            *promised.iface, *closure, *g.impl, stdx::none, m.src_of(*closure)))};
        member.captures      = std::move(read.captures);
        member.pack_captures = std::move(read.pack_captures);
    }
    analyzer sig{comp_, *promised.iface->owner};
    sig.enter(member);
    sig.caller_location_ = default_place_;
    for (usize i{0}; i < before.size(); ++i) { sig.bind(params[i], before[i]); }
    record_reader p{m, m.data_of(params[before.size()]).pl.extra};
    const auto&   at{m.src_of(params[before.size()])};
    p.skip_str();
    const auto type_body{p.body_field()};
    auto       given{TRY(default_of(sig, p.body_field(), src))};
    if (written_type(m, type_body) == well_known::auto_type) { return given; }
    auto&      declared{*TRY(sig.signature_type(type_body, at))};
    const auto scope{sig.comptime_scope()};
    return sig.coerce_to(given, declared, at, {.what = use_site::kind::STORE});
}

auto analyzer::note_default(types::type&             type,
                            const unit&              owner,
                            std::string_view         param,
                            usize                    at,
                            gsl::span<const inst_id> fallback) -> void {
    defaulted_types_.emplace_back(defaulted_type{
        .type  = &type,
        .param = param,
        .at    = at,
        .note  = comp_.located_note(owner,
                                    owner.uir->src_of(fallback.back()),
                                    fmt::format("`{}` is '{}' here by its default",
                                                param,
                                                comp_.ctx().type_display_name(type))),
        .call  = calling_,
    });
}

auto analyzer::default_type(gsl::span<const inst_id> type_body,
                            gsl::span<const inst_id> fallback,
                            const source&            src) -> result<gsl::not_null<types::type*>> {
    const auto written{written_type(mod(), type_body)};
    if (written != well_known::auto_type && !is_impl_fn(mod(), type_body)) {
        auto& declared{*TRY(pattern_type(type_body, src))};
        if (!holds_auto(declared)) { return &declared; }
    }
    // What `auto` is shows from the default, which nothing runs to say
    const auto outer{std::exchange(only_types_, true)};
    const auto restore{gsl::finally([&] { only_types_ = outer; })};
    const auto out{TRY(analyze_body(fallback))};
    ASSERT(out.yielded, "a default is an expression");
    if (written != well_known::auto_type && !is_impl_fn(mod(), type_body)) {
        auto&      declared{*TRY(pattern_type(type_body, src))};
        const auto pattern{declared.get_data().as_opt<types::ctor_pattern>()};
        if (pattern && awaits_type(*out.yielded)) {
            return settled_instance(*pattern, *out.yielded, src);
        }
        return matched_type(declared, *out.yielded, src);
    }
    return &inferred_type(*out.yielded);
}

auto analyzer::bind_generic(generic_fn& g, gsl::span<const call_arg> args, const source& src)
    -> result<generic_binding> {
    // Once too deep, each call on the way back gives up as well, where it would try again
    comp_.binding_overflowed() |= comp_.binding_depth() >= MAX_BINDING_DEPTH;
    if (comp_.binding_overflowed()) {
        return comp_.report(
            u_,
            src,
            sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
            fmt::format("Calling '{}' needs calls that its parameters' types or its "
                        "`where` clause make, without end",
                        generic_source_name(g)));
    }
    ++comp_.binding_depth();
    const auto unbound{gsl::finally([&] {
        if (--comp_.binding_depth() == 0) { comp_.binding_overflowed() = false; }
    })};

    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    param_body{rec.body_field()};
    const auto    params{params_of(m, param_body)};
    const auto    ret{rec.body_field()};
    rec.skip_body().skip_u32().skip_u32().skip_body();
    const auto bounds{impl_bounds_of(rec)};

    // A bound counts the written parameters, which a method's `self` comes before
    const bool has_self{!params.empty() && [&] {
        record_reader p{m, m.data_of(params.front()).pl.extra};
        p.skip_str().skip_body().skip_body();
        return (p.u32_field() & flags::PARAM_SELF) != 0;
    }()};
    const auto bounds_param{[&](const impl_bound& bound, usize i) {
        return bound.param + (has_self ? 1UZ : 0UZ) == i;
    }};

    // Parameter types are read in the template's scope, where earlier parameters are bound
    analyzer sig{comp_, *g.owner};
    sig.asked_at_.emplace(instance_use{
        .u   = &u_,
        .src = src,
        .by  = fn_.transform([](instance& f) -> const instance& { return f; }),
        .within =
            fn_ ? stdx::none : scope_.transform([](nominal& n) -> const nominal& { return n; }),
    });
    sig.enter(member_context{.captures      = g.captures,
                             .pack_captures = g.pack_captures,
                             .self_type     = g.self_type,
                             .scope         = g.scope,
                             .impl          = g.impl,
                             .bounds        = g.bounds});
    sig.caller_location_ = default_place_;
    // Bounds reading earlier params (e.g. `impl Fn(x: T)`) defer until prior params bind
    std::vector<inst_id> pending;
    const auto           prepare_pending{[&] {
        std::erase_if(pending, [&](inst_id inst) {
            const auto before{comp_.speculate()};
            if (sig.prepare(inst)) { return true; }
            comp_.abandon(before);
            return false;
        });
    }};
    for (const auto inst : param_body) {
        if (m.tag_of(inst) != tag::param) { pending.emplace_back(inst); }
    }
    prepare_pending();

    generic_binding binding{.key = {.fn = &g, .args = {}}};
    // The mutability that the argument of a `&mut? auto` has
    stdx::option<types::mut::mutability_modifiers> settled_mut;
    bool                                           settled_const{false};
    const auto                                     defaulted_before{defaulted_types_.size()};
    const auto                                     hold{[&](std::vector<held_bound> held) {
        binding.bounds.insert(binding.bounds.end(), held.begin(), held.end());
    }};
    // What each parameter so far is, for a default the interface of the method writes
    std::vector<operand> settled_params;
    for (usize i{0}; i < params.size(); ++i) {
        prepare_pending();
        const auto    param{params[i]};
        record_reader p{m, m.data_of(param).pl.extra};
        const auto    param_name{p.str_field()};
        const auto    type_body{p.body_field()};
        const auto    fallback{p.body_field()};
        const auto    param_flags{p.u32_field()};
        const auto    modifier{p.u32_field()};
        const auto&   param_src{m.src_of(param)};

        if ((param_flags & flags::PARAM_SELF) != 0) {
            const auto how{static_cast<ast::type_modifier::modifier>(modifier)};
            const auto self{comp::members{comp_}.self_param_type({.self_type = g.self_type}, how)};
            if (!self) {
                return comp_.report(*g.owner,
                                    param_src,
                                    sema::error::ILLEGAL_SELF_PARAMETER,
                                    "Self parameters may only be used inside member functions");
            }
            binding.self_modifier.emplace(how);
            sig.bind(param, operand{gir::value{gir::local_id{}, *self}});
            settled_params.emplace_back(gir::value{gir::local_id{}, *self});
            binding.key.args.emplace_back(interned_type(*self));
            binding.bindings.emplace_back<param_binding>({.value = stdx::none, .has_slot = true});
            binding.slots.emplace_back(self.get());
            continue;
        }

        ASSERT(modifier == 0, "AstGen gives only a `self` parameter a modifier");

        // A pack takes every argument left, each in a GIR parameter of its own
        if ((param_flags & flags::PARAM_PACK) != 0) {
            ASSERT(i + 1 == params.size(), "the parser keeps a pack last");
            const bool                 untyped{type_body.empty() ||
                                               written_type(m, type_body) == well_known::auto_type};
            stdx::option<types::type&> declared;
            if (!untyped) { declared.emplace(*TRY(sig.pattern_type(type_body, param_src))); }

            // A `comptime` pack binds each argument's value, like a run of `comptime x: auto`
            if ((param_flags & flags::PARAM_COMPTIME) != 0) {
                std::vector<ip::index> values;
                for (usize j{i}; j < args.size(); ++j) {
                    const use_site use{
                        .what      = use_site::kind::ARGUMENT,
                        .arg_index = written_arg(j),
                        .callee    = comp_.lasting_name(generic_source_name(g)),
                    };
                    const auto taken{declared && holds_auto(*declared)
                                         ? stdx::option<types::type&>{*TRY(
                                               matched_type(*declared, args[j].value, src))}
                                         : declared};
                    const auto index{TRY(comptime_argument(args[j], taken, use, src, param_name))};
                    auto&      type{taken ? *taken : type_of(operand{index})};
                    for (const auto& bound : bounds) {
                        if (bounds_param(bound, i)) {
                            hold(TRY(check_bound(sig, bound, type, g, param, args[j], src)));
                        }
                    }
                    binding.key.args.emplace_back(index);
                    binding.mangled_params.emplace_back(comp::generics{comp_}.mangle_type(type));
                    binding.comptime_suffixes.emplace_back(
                        fmt::format("_cx{}", comp_.mangle_value(index)));
                    values.emplace_back(index);
                }

                // A later type may read the pack, as `[rest.len]T` does
                sig.bind_comptime_pack(param, values);
                binding.bindings.emplace_back<param_binding>({
                    .value       = stdx::none,
                    .has_slot    = false,
                    .pack_size   = args.size() - std::min(i, args.size()),
                    .pack_values = std::move(values),
                });
                break;
            }

            std::vector<gsl::not_null<types::type*>> element_types;
            for (usize j{i}; j < args.size(); ++j) {
                // A `void` value is passed like any other
                auto& type{declared && holds_auto(*declared)
                               ? *TRY(matched_type(*declared, args[j].value, src))
                           : declared ? *declared
                           : is_aggregate_literal(args[j].value)
                               ? *TRY(initializers{*this}.literal_type(
                                     args[j].value.as<anon_init>().inst, src))
                               : pack_element_type(args[j].value)};

                // An `impl I...` bound holds for every argument, an untyped one in its default type
                for (const auto& bound : bounds) {
                    if (!bounds_param(bound, i)) { continue; }
                    auto& bounded{types::is_comptime_numeric(type.get_kind())
                                      ? comp_.ctx().default_concrete(type)
                                      : type};
                    hold(TRY(check_bound(sig, bound, bounded, g, param, args[j], src)));
                }

                const bool passed{types::is_value_type(type.get_kind()) ||
                                  type.get_kind() == types::type_kind::VOID_};
                if (!passed || types::is_comptime_numeric(type.get_kind())) {
                    return comp_.report(u_,
                                        src,
                                        sema::error::COMPILE_TIME_ONLY_VALUE,
                                        fmt::format("Argument {} is a '{}', which only exists at "
                                                    "compile time and can't join a pack",
                                                    j + 1,
                                                    comp_.ctx().type_display_name(type)));
                }

                binding.key.args.emplace_back(interned_type(type));
                binding.slots.emplace_back(&type);
                binding.mangled_params.emplace_back(comp::generics{comp_}.mangle_type(type));
                element_types.emplace_back(&type);
            }

            // A later type may ask the pack's length or its elements' types, never their values
            sig.bind_placeholder_pack(param, element_types);
            binding.bindings.emplace_back<param_binding>({
                .value     = stdx::none,
                .has_slot  = true,
                .pack_size = args.size() - std::min(i, args.size()),
            });
            break;
        }

        // One left off is its default, read where the parameters before it are bound
        const bool defaulted{i >= args.size() || args[i].left_off};
        const auto promised{defaulted && fallback.empty() ? comp::left_out{comp_}.promised(g)
                                                          : stdx::none};
        bool       runs{defaulted && !promised && (param_flags & flags::PARAM_COMPTIME) == 0 &&
                        !is_literal_default(m, fallback)};
        // What is wrong with a default is so for this call, which left it off
        const auto wrong{comp_.diagnostic_count()};
        const auto blamed{[&](auto&& made) {
            if (!made) {
                comp_.note_last_error(
                    wrong,
                    comp_.located_note(
                        u_, src, fmt::format("`{}` is left to its default here", param_name)));
            }
            return std::forward<decltype(made)>(made);
        }};
        const auto shown{runs ? stdx::option<types::type&>{*TRY(
                                    blamed(sig.default_type(type_body, fallback, param_src)))}
                              : stdx::none};
        // One that no run-time value has is bound to its value, as a written one is
        if (shown && types::only_at_comptime(*shown)) { runs = false; }
        operand arg{!defaulted ? args[i].value
                    : runs     ? operand{gir::value{gir::local_id{}, *shown}}
                    : promised ? TRY(blamed(promised_default(*promised, g, settled_params, src)))
                               : TRY(blamed(default_of(sig, fallback, src)))};
        if (defaulted) { binding.picked.emplace_back(i, arg); }
        const auto                 written{defaulted ? stdx::none : args[i].written};
        const bool                 is_auto{written_type(m, type_body) == well_known::auto_type ||
                                           is_impl_fn(m, type_body)};
        stdx::option<types::type&> declared;
        if (!is_auto) { declared.emplace(*TRY(sig.pattern_type(type_body, param_src))); }

        // An `auto` says nothing of a call that waits for its type, which its defaults then give
        // A pattern gives a `.tag(x)` its type itself
        const auto of_tags{[&](this const auto& self, const operand& op) -> bool {
            const auto merged{op.as_opt<merge_ref>()};
            return merged ? std::ranges::any_of(
                                merges_[merged->index].arrivals, self, &incoming::value)
                          : op.is<implicit_call>() || op.is<implicit_unwrap>();
        }};
        if ((is_auto || (declared && holds_auto(*declared) && !of_tags(arg))) &&
            waits_within(arg)) {
            arg = TRY(settled(arg, src, written ? as_inst(*written) : stdx::none));
            binding.picked.emplace_back(i, arg);
        }

        // Several impls' methods are the one with the signature the parameter asks for
        const auto pick_for{[&](const types::type& pattern) -> result<void> {
            const auto set{arg.as_opt<method_set>()};
            const auto signature{pattern.get_data().as_opt<types::function>()};
            if (!set || !signature) { return {}; }
            const auto at{written.and_then(as_inst)};
            arg = TRY(method_sets{*this}.pick_as(*set, *signature, at ? src_of(*at) : src));
            binding.picked.emplace_back(i, arg);
            return {};
        }};
        for (const auto& bound : bounds) {
            if (!bounds_param(bound, i) || !arg.is<method_set>()) { continue; }
            for (const auto listed : bound.interfaces) {
                TRY(sig.prepare_bound(g.func, listed));
                TRY(pick_for(*TRY(sig.resolve_type(listed, param_src))));
            }
        }

        // An `impl Fn(...)` parameter takes a callable of exactly that signature
        if (is_impl_fn(m, type_body)) {
            const auto& pattern{*TRY(sig.eval_type(type_body, param_src))};
            TRY(pick_for(pattern));
            if (const auto why{callable_mismatch(pattern, arg)}) {
                record_reader param_rec{m, m.data_of(param).pl.extra};
                const auto    pname{param_rec.str_field()};
                const auto    at{written.and_then(as_inst)};
                return comp_.report(u_,
                                    at ? src_of(*at) : src,
                                    sema::error::UNSATISFIED_BOUND,
                                    fmt::format("`{}` does not match `impl Fn` parameter `{}`: {}",
                                                comp_.ctx().type_display_name(type_of(arg)),
                                                pname,
                                                *why));
            }
        }

        // A method picked here isn't what is written, which would name all of them again
        const bool picked{!binding.picked.empty() && binding.picked.back().first == i};
        call_arg   given{.value = arg, .written = picked ? stdx::none : written};

        // An untyped literal like `.empty` takes the instance a `Ctor(auto)` settles on
        const auto pattern{declared ? declared->get_data().as_opt<types::ctor_pattern>()
                                    : stdx::none};
        // A default is read, and reported if it's wrong, where it is written
        auto&       reader{defaulted ? sig : *this};
        const auto& read_at{!defaulted         ? src
                            : fallback.empty() ? param_src
                                               : m.src_of(fallback.back())};
        if (pattern && awaits_type(arg)) {
            declared.emplace(*TRY(reader.settled_instance(*pattern, arg, read_at)));
        } else if (pattern && types::only_at_comptime(type_of(arg))) {
            declared.emplace(*TRY(reader.matched_type(*declared, arg, read_at)));
        }
        if (defaulted && !runs && declared && !declared->get_data().is<types::ctor_pattern>() &&
            !holds_auto(*declared)) {
            arg = TRY(sig.coerce_to(arg, *declared, read_at, {.what = use_site::kind::STORE}));
            binding.picked.back().second = arg;
            given.value                  = arg;
        }
        // A value known at compile time is bound as the type its pattern takes from it
        const bool takes_value{(param_flags & flags::PARAM_COMPTIME) != 0 && declared && !pattern &&
                               declared->get_kind() != types::type_kind::AUTO &&
                               holds_auto(*declared)};
        if (takes_value) { declared.emplace(*TRY(matched_type(*declared, arg, src))); }
        const bool settled_comptime{pattern && types::only_at_comptime(*declared)};

        // An untyped argument to `auto`, or a parameter whose type is untyped, binds its value
        const bool comptime_numeric_arg{
            (is_auto && types::is_comptime_numeric(type_of(arg).get_kind())) ||
            (declared && types::is_comptime_numeric(declared->get_kind()))};
        const bool binds_type{declared && declared->get_kind() == types::type_kind::TYPE};
        if ((param_flags & flags::PARAM_COMPTIME) != 0 || binds_type || comptime_numeric_arg ||
            settled_comptime) {
            const use_site use{
                .what      = use_site::kind::ARGUMENT,
                .arg_index = written_arg(i),
                .callee    = comp_.lasting_name(generic_source_name(g)),
            };
            const auto errors{comp_.diagnostic_count()};
            const auto taken{comptime_argument(given,
                                               declared,
                                               use,
                                               src,
                                               param_name,
                                               inferred_comptime_reason(*g.owner, g.func, param))};
            if (!taken && !defaulted) { left_out{*this}.explain_landing(g, args, i, src, errors); }
            const auto index{TRY(taken)};
            auto&      type{declared ? *declared : type_of(arg)};
            for (const auto& bound : bounds) {
                if (bounds_param(bound, i)) {
                    hold(TRY(check_bound(sig, bound, type, g, param, given, src)));
                }
            }
            if (defaulted && !fallback.empty() && comp_.constants().is_type(index)) {
                const auto self{(record_reader{m, m.data_of(params.front()).pl.extra}
                                     .skip_str()
                                     .skip_body()
                                     .skip_body()
                                     .u32_field() &
                                 flags::PARAM_SELF) != 0};
                note_default(comp_.constants().type_at(index),
                             *g.owner,
                             param_name,
                             i - (self ? 1 : 0),
                             fallback);
            }
            sig.bind(param, operand{index});
            settled_params.emplace_back(index);
            binding.key.args.emplace_back(index);
            binding.bindings.emplace_back<param_binding>({.value = index, .has_slot = binds_type});
            if (binds_type) {
                // A type parameter keeps a slot of its own, which every call leaves undefined
                binding.slots.emplace_back(&type);
                // An `undefined` type, as in Zig, is an error only where the body uses it
                binding.mangled_params.emplace_back(
                    comp_.constants().is_type(index)
                        ? comp::generics{comp_}.mangle_type(comp_.constants().type_at(index))
                        : std::string{"undefined"});
                continue;
            }

            // An array argument keeps its array type in the symbol
            const bool array_arg{!comp_.constants().is_type(index) &&
                                 type_of(arg).get_kind() == types::type_kind::ARRAY};
            // A compile-time function keeps its own thin type, and is spelled by what it is
            const auto  function{comp_.const_function(index)};
            const auto& spelled{array_arg  ? type_of(arg)
                                : function ? type_of(operand{index})
                                           : type};
            binding.mangled_params.emplace_back(comp::generics{comp_}.mangle_type(spelled));
            binding.comptime_suffixes.emplace_back(fmt::format("_cx{}", comp_.mangle_value(index)));
            continue;
        }

        // A type is only ever a compile-time argument
        if (const auto known{comptime_value(arg)};
            is_auto && known && comp_.constants().is_type(*known)) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("Argument {} of '{}' is a type, which only a "
                                            "'comptime' parameter takes",
                                            written_arg(i),
                                            generic_source_name(g)));
        }

        // An untyped `.{ ... }` given to an `auto` parameter has the type its values make
        const bool tuple_arg{is_auto && is_aggregate_literal(arg)};

        if (is_auto && arg.is<enum_literal>()) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("Argument {} is an enum literal, which only exists at "
                                            "compile time; make the parameter `comptime`, or pass "
                                            "an enum value",
                                            written_arg(i)));
        }

        auto& type{tuple_arg ? *TRY(initializers{*this}.literal_type(arg.as<anon_init>().inst, src))
                   : is_auto && arg.is<pack_ref>()
                       ? *TRY(initializers{*this}.pack_tuple_type(arg.as<pack_ref>(), src))
                   : declared && placeholder_args_ && !holds_auto(*declared) ? *declared
                   : declared ? *TRY(matched_type(*declared, arg, src))
                              : inferred_type(arg)};
        if (declared && declared->is_poly() && holds_auto(*declared)) {
            // Only as writable as the least writable of them
            if (!settled_mut || type.is_constant()) {
                settled_mut.emplace(type.get_key().get_mut());
                settled_const = type.is_constant();
            }
        }

        for (const auto& bound : bounds) {
            if (bounds_param(bound, i)) {
                hold(TRY(check_bound(sig, bound, type, g, param, given, src)));
            }
        }

        // A `void` or `undefined` value is passed like any other
        const bool passed{types::is_value_type(type.get_kind()) ||
                          type.get_kind() == types::type_kind::VOID_ ||
                          type.get_kind() == types::type_kind::UNDEFINED};
        if (!passed || types::is_comptime_numeric(type.get_kind())) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPILE_TIME_ONLY_VALUE,
                                fmt::format("'{}' only exists at compile time; mark the parameter "
                                            "`comptime`",
                                            comp_.ctx().type_display_name(type)));
        }

        // A later type may ask a runtime parameter's type but never its value
        sig.bind(param, operand{gir::value{gir::local_id{}, type}});
        settled_params.emplace_back(gir::value{gir::local_id{}, type});
        binding.key.args.emplace_back(interned_type(type));
        binding.bindings.emplace_back<param_binding>({.value = stdx::none, .has_slot = true});
        binding.slots.emplace_back(&type);
        // A function item or closure passed as a `dyn Fn` keeps its own type in the symbol
        const bool spelled_as_type{is_untyped_literal(arg) && sized_by_param(m, type_body, params)};
        const auto item{arg.as_opt<function_ref>()};
        const bool erased_param{type.get_kind() == types::type_kind::FUNCTION};
        const auto closure{erased_param ? comp_.closure_body(type_of(arg)) : stdx::none};
        const auto arg_kind{type_of(arg).get_kind()};
        // An `auto` pattern is spelled by the type it takes
        const bool  array_for_slice{type.get_kind() == types::type_kind::SLICE &&
                                    arg_kind == types::type_kind::ARRAY &&
                                    !is_auto_pattern(m, type_body)};
        const auto  pointee{types::pointee_of(type_of(arg))};
        const bool  function_ref_arg{erased_param && arg_kind == types::type_kind::REFERENCE &&
                                     pointee && pointee->get_kind() == types::type_kind::FUNCTION};
        std::string spelled{comp::generics{comp_}.mangle_type(item && erased_param ? *item->fn->type
                                                              : array_for_slice || function_ref_arg
                                                                  ? type_of(arg)
                                                                  : type)};
        if (closure) {
            const auto& env{type_of(arg).get_data().as<types::closure_t>()};
            spelled = fmt::format(
                "{}_{}", closure->symbol, comp::generics{comp_}.mangle_type(env.signature));
        }

        binding.mangled_params.emplace_back(spelled_as_type ? std::string{"type"}
                                                            : std::move(spelled));
    }

    // With every parameter bound, what still can't be known is an error of its own
    for (const auto inst : pending) { TRY(sig.prepare(inst)); }

    // A `where` clause holds for these arguments, or the call is reported where it's made
    if (const auto wheres{func_where(m, g.func)}; !wheres.empty() && !placeholder_args_) {
        const auto failed{TRY(where{sig}.failed_where_item(wheres))};
        if (failed && !where{*this}.is_given(*failed)) {
            std::vector<diagnostic_note> notes;
            for (const auto& defaulted : defaulted_types_ | std::views::drop(defaulted_before)) {
                notes.emplace_back(defaulted.note);
            }
            return where{*this}.report_unmet(*failed,
                                             g.name.contains('#') ? called_name(g)
                                                                  : std::string{g.name},
                                             *g.owner,
                                             src,
                                             std::move(notes));
        }
        // What the return type names by a bounded parameter comes from its bound, as in the body
        const bool made{comp_.has_instance(binding.key)};
        if (!made || ret.size() > 1) {
            auto held{TRY(where{sig}.held_bounds(wheres))};
            // A type written in the signature keeps them
            sig.enter_bounds(comp_.bounds_within(sig.bounds_, held));
            if (!made) { hold(std::move(held)); }
        }
    }

    if (written_type(m, ret) == well_known::auto_type) {
        binding.infers_return = true;
        binding.return_type.emplace(builtin(types::type_kind::AUTO));
        return binding;
    }

    // A `Ctor(auto)` return is inferred, and the result is checked against it
    TRY(comp_.enter_return_type(binding.key, u_, src));
    const auto left{gsl::finally([&] { comp_.leave_return_type(); })};
    auto&      returned{*TRY(sig.signature_type(ret, m.src_of(g.func)))};
    binding.infers_return = returned.get_data().is<types::ctor_pattern>();
    // One whose type is written has its say where the call is
    const bool asks{std::ranges::any_of(
        binding.slots, [](const auto slot) { return slot->is_poly() && !holds_auto(*slot); })};
    if (asks && !settled_const) { settled_mut.reset(); }
    // What a `&mut? auto` was given settles `mut?` for the whole instance
    binding.return_type.emplace(settled_mut ? *TRY(with_mutability(returned, *settled_mut, src))
                                            : returned);
    return binding;
}

auto analyzer::inferred_comptime_reason(const unit& owner, inst_id func, inst_id param)
    -> stdx::option<std::string> {
    const auto&   m{*owner.uir};
    record_reader p{m, m.data_of(param).pl.extra};
    p.skip_str().skip_body().skip_body();
    const auto bits{p.u32_field()};
    if ((bits & flags::PARAM_COMPTIME) == 0 || (bits & flags::PARAM_COMPTIME_WRITTEN) != 0) {
        return stdx::none;
    }

    // The parser notes where the body reads the parameter at compile time
    const auto& tree{owner.source->ast};
    const auto  fn_node{m.src_of(func).as_opt<ast::node_id>()};
    const auto  param_node{m.src_of(param).as_opt<ast::node_id>()};
    const auto  fn{fn_node ? tree.get_as_opt<ast::function_expr>(*fn_node) : stdx::none};
    if (!fn || !param_node) { return stdx::none; }
    const auto written{std::ranges::find_if(fn->parameters, [&](const auto& candidate) {
        return ast::node_id{candidate.name}.get_index() == param_node->get_index();
    })};
    if (written == fn->parameters.end()) { return stdx::none; }

    const auto token{
        written->explicit_type
            ? stdx::option<syntax::token_type_t>{written->explicit_type->get_token_type()}
            : stdx::none};
    if (token == syntax::token_type_t::COMPTIME_INT_TYPE ||
        token == syntax::token_type_t::COMPTIME_FLOAT_TYPE) {
        return std::string{"; the parameter is compile-time because an untyped number only "
                           "exists at compile time"};
    }

    if (!written->comptime_read) {
        return std::string{"; the parameter is compile-time because this function reads it in a "
                           "compile-time position"};
    }

    return fmt::format("; '{}' is compile-time because the function reads it at compile time at "
                       "{}:{}{}",
                       tree.get_as<ast::identifier_expr>(*param_node).name,
                       owner.source->path.string(),
                       tree.location_of(*written->comptime_read),
                       written->comptime_read_in_const
                           ? ", in a `const` initializer (use `let` to read it at runtime)"
                           : "");
}

auto analyzer::comptime_argument(const call_arg&                  arg,
                                 stdx::option<types::type&>       declared,
                                 const use_site&                  use,
                                 const source&                    src,
                                 std::string_view                 name,
                                 const stdx::option<std::string>& reason) -> result<ip::index> {
    // An untyped parameter holds an enum literal by its name
    if (const auto literal{arg.value.as_opt<enum_literal>()}; literal && !declared) {
        return literal_value(*literal);
    }

    // A generic passed at compile time is instantiated there, away from its environment
    const auto generic{comp_.closure_generic(type_of(arg.value))};
    if (generic && generic->env) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "a compile-time function argument must capture only compile-time "
                            "constants");
    }

    // An untyped number is never read out of the address of one
    if (declared && types::is_comptime_numeric(declared->get_kind()) &&
        types::pointee_of(type_of(arg.value))) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("Argument {} of type '{}' is not assignable to parameter "
                                        "type '{}'",
                                        use.arg_index,
                                        comp_.ctx().type_display_name(type_of(arg.value)),
                                        comp_.ctx().type_display_name(*declared)));
    }

    // Only what this argument's evaluation needed at runtime can explain why it failed
    comp_.forget_runtime_site();
    auto known{[&] -> result<operand> {
        const auto scope{comptime_scope()};
        auto       value{arg.value};

        // An argument built at runtime from constants is run again at compile time
        if (!comptime_value(value) && arg.written && !is_untyped_literal(value)) {
            value = TRY(reevaluate(*arg.written, src));
        }

        if (declared) { value = TRY(coerce_to(value, *declared, src, use)); }

        // A generic with no environment, like a type constructor, is passed as its value
        if (const auto g{value.as_opt<generic_ref>()}; g && !g->fn->env) {
            return operand{TRY(comp_.generic_value(*g->fn))};
        }
        // An instance is named by what heap memory holds, which is frozen so it can't change
        const auto known{TRY(freeze_heap(TRY(require_comptime(value, src)), src))};

        // A `comptime` parameter takes a function as a copy of it
        if (const auto fn{comp_.plain_function(known)}; fn && fn->bindings.empty()) {
            return operand{TRY(comp_.comptime_function(*fn, {}))};
        }

        return operand{known};
    }()};
    if (is_comptime()) {
        if (!known) { return stdx::err{known.error()}; }
        return *comptime_value(*known);
    }

    // Reported at the arg, naming its param; body-inferred comptime params note why it's needed
    if (!known && known.error() == stop::RUNTIME) {
        // A name's ref is the binding it names, so the call's own argument says where it's written
        const auto written{arg.written.and_then(as_inst)};
        const auto at{use.arg_index > 0 ? arg_src(src, use.arg_index - 1) : stdx::none};
        return comp_.report_runtime_need(
            u_,
            at        ? *at
            : written ? src_of(*written)
                      : src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            fmt::format("argument to a comptime parameter must be a compile-time constant, but "
                        "the one for `comptime {}` is only known at runtime{}",
                        name,
                        reason.value_or("")));
    }

    const auto checked{TRY(at_comptime_boundary(std::move(known), src))};
    return *comptime_value(checked);
}

auto analyzer::written_arg(usize i) const -> usize {
    return std::max<usize>(i + 1 - (binding_receiver_ ? 1 : 0), 1);
}

namespace {} // namespace

auto analyzer::ctor_pattern(generic_fn& g, gsl::span<const call_arg> args)
    -> result<stdx::option<types::type&>> {
    std::vector<ip::index> values;
    bool                   patterned{false};
    for (const auto& arg : args) {
        const auto known{comptime_value(arg.value)};
        if (!known) { return stdx::option<types::type&>{}; }
        values.emplace_back(*known);
        patterned = patterned || (comp_.constants().is_type(*known) &&
                                  holds_auto(comp_.constants().type_at(*known)));
    }
    if (!patterned) { return stdx::option<types::type&>{}; }

    const auto& signature{TRY(comp_.generic_value_type(g))->get_data()};
    const auto  fn{signature.as_opt<types::function>()};
    if (!fn || fn->return_type.get_kind() != types::type_kind::TYPE) {
        return stdx::option<types::type&>{};
    }

    // A capturing ctor has no value of its own, so only arguments it's given settle its instance
    const auto ctor{g.env ? stdx::none : stdx::option<ip::index>{TRY(comp_.generic_value(g))}};
    return stdx::option<types::type&>{comp::generics{comp_}.make_ctor_pattern(g, values, ctor)};
}

auto analyzer::bound_type(types::type& declared, const operand& value, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto pattern{declared.get_data().as_opt<types::ctor_pattern>()};
    if (!pattern) { return &declared; }
    if (awaits_type(value)) { return settled_instance(*pattern, value, src); }

    auto& given{type_of(value)};
    if (const auto why{comp::generics{comp_}.ctor_pattern_mismatch(*pattern, given)}) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("a value of type '{}' doesn't match '{}' ({})",
                                        comp_.ctx().type_display_name(given),
                                        pattern->display,
                                        *why));
    }
    return &given;
}

auto analyzer::settled_instance(const types::ctor_pattern&   pattern,
                                stdx::option<const operand&> literal,
                                const source& src) -> result<gsl::not_null<types::type*>> {
    const auto g{pattern.ctor.and_then([&](ip::index v) { return comp_.known_generic(v); })};
    const auto unsettled{[&](usize j) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("an untyped literal doesn't say what argument {} of '{}' "
                                        "is; write the instance's type before it",
                                        j + 1,
                                        pattern.display));
    }};
    if (!g) { return unsettled(0); }

    const auto& m{*g->owner->uir};
    auto&       constants{comp_.constants()};
    const auto  param_bodies{[&](usize j) {
        record_reader p{m, m.data_of(inst_id{pattern.params[j]}).pl.extra};
        p.skip_str();
        const auto type_body{p.body_field()};
        return std::pair{type_body, p.body_field()};
    }};

    // A bare `auto` over a type parameter with no default is open, for the literal to fill
    std::vector<usize> open;
    for (usize j{0}; j < pattern.args.size() && j < pattern.params.size(); ++j) {
        const auto want{pattern.args[j]};
        const auto [type_body, fallback]{param_bodies(j)};
        if (constants.is_type(want) &&
            constants.type_at(want).get_kind() == types::type_kind::AUTO &&
            !constants.type_at(want).get_data().is<types::ctor_pattern>() && fallback.empty() &&
            written_type(m, type_body) == well_known::type_type) {
            open.emplace_back(j);
        }
    }

    const auto build{[&](gsl::span<const stdx::option<ip::index>> chosen)
                         -> result<gsl::not_null<types::type*>> {
        analyzer              defaults{comp_, *g->owner};
        std::vector<call_arg> args;
        for (usize j{0}; j < pattern.params.size(); ++j) {
            const inst_id param{pattern.params[j]};
            const auto [type_body, fallback]{param_bodies(j)};

            stdx::option<ip::index> value{chosen[j]};
            if (!value && j < pattern.args.size()) {
                const auto want{pattern.args[j]};
                const auto spelled{constants.is_type(want)
                                       ? stdx::option<types::type&>{constants.type_at(want)}
                                       : stdx::none};
                if (!spelled || !holds_auto(*spelled)) {
                    value = want;
                } else if (const auto nested{spelled->get_data().as_opt<types::ctor_pattern>()}) {
                    value = TRY(settled_instance(*nested, stdx::none, src))->get_ip_index();
                } else if (spelled->get_kind() != types::type_kind::AUTO) {
                    return unsettled(j);
                }
            }
            if (!value && !fallback.empty()) {
                value = defaults.comptime_value(TRY(defaults.eval_comptime(fallback)));
            }
            if (!value && written_type(m, type_body) == well_known::type_type) {
                value = builtin(types::type_kind::COMPTIME_INT).get_ip_index();
            }
            if (!value) { return unsettled(j); }

            defaults.bind(param, operand{*value});
            args.emplace_back(call_arg{.value = operand{*value}});
        }

        const auto made{TRY(call_generic(*g, std::move(args), src, src))};
        const auto known{comptime_value(made)};
        ASSERT(known && constants.is_type(*known), "a type constructor's instance is a type");
        return &constants.type_at(*known);
    }};

    std::vector<stdx::option<ip::index>> chosen(pattern.params.size());
    auto&                                base{*TRY(build(chosen))};
    const auto call{literal ? literal->as_opt<implicit_call>() : stdx::none};
    if (!call || open.empty() || mod().tag_of(call->inst) != tag::call) { return &base; }

    // `.name(args)` fills an open slot with an argument's type if the slot is typed as such
    auto       rec{record(call->inst)};
    const auto named{as_inst(*rec.ref_field())};
    rec.skip_ref();
    const auto args{rec.refs_field()};
    const auto name{mod().string(mod().data_of(*named).str)};
    using param_types = std::vector<gsl::not_null<types::type*>>;
    const auto params_of_member{[&](types::type& owner) -> stdx::option<param_types> {
        const auto before{comp_.speculate()};

        // `.variant(payload)` builds a union's variant, whose payload is its one parameter
        const bool resolved{comp_.require_fields(u_, src, owner).has_value()};
        if (const auto ut{owner.get_data().as_opt<types::union_t>()}; ut && resolved) {
            const auto at{index_of(ut->field_names, name)};
            if (at && *at < ut->fields.size() && ut->fields[*at]) {
                return param_types{&*ut->fields[*at]};
            }
        }

        const auto member{bounds{*this}.member_of(owner, name, src)};
        const auto fn{member ? type_of(*member).get_data().as_opt<types::function>() : stdx::none};
        if (!fn) {
            comp_.abandon(before);
            return stdx::none;
        }
        return param_types{fn->params.begin(), fn->params.end()};
    }};
    const auto base_params{params_of_member(base)};
    if (!base_params) { return &base; }

    for (const auto j : open) {
        for (usize k{0}; k < args.size() && k < base_params->size(); ++k) {
            const auto& given{type_of(TRY(resolve(args[k], src)))};
            if (types::is_comptime_numeric(given.get_kind()) || types::only_at_comptime(given)) {
                continue;
            }

            chosen[j] = given.get_ip_index();
            const auto before{comp_.speculate()};
            const auto tried{build(chosen)};
            const auto params{tried ? params_of_member(**tried) : stdx::none};
            const bool fills{params && k < params->size() &&
                             !types::is_same_unqualified(*(*base_params)[k], *(*params)[k]) &&
                             types::is_same_unqualified(*(*params)[k], given)};
            if (fills) { break; }
            comp_.abandon(before);
            chosen[j] = stdx::none;
        }
    }
    return build(chosen);
}

auto analyzer::call_generic(generic_fn&                     g,
                            std::vector<call_arg>           args,
                            const source&                   src,
                            const source&                   callee_src,
                            const stdx::option<gir::value>& env) -> result<operand> {
    PROFILE_FUNCTION();
    if (g.dispatch) { return call_dispatched(g, std::move(args), src); }
    if (comp_.is_drop_function(g) && args.size() == 1) {
        if (TRY(drops{*this}.drop_captures(args.front().value, src))) { return void_value(); }
    }
    // A function handed over by name has the type its body gives it, not the `auto` it wrote
    for (const auto& arg : args) { TRY(settle_inferred(arg.value, src)); }

    // A type constructor called with an `auto` among its arguments is the pattern of its instances
    if (const auto pattern{TRY(ctor_pattern(g, args))}) { return operand{pattern->get_ip_index()}; }

    // A call over a stand-in checks the callee's bounds but never makes its body
    const bool over_stand_ins{
        comp_.checking_bounds() && std::ranges::any_of(args, [&](const call_arg& arg) {
            const auto known{comptime_value(arg.value)};
            auto&      type{known && comp_.constants().is_type(*known)
                                ? comp_.constants().type_at(*known)
                                : type_of(arg.value)};
            return is_unknown(arg.value) ||
                   comp::bounded_bodies{comp_}.stand_in_within(type).has_value();
        })};
    if (!comp_.checking_bounds()) { comp::bounded_bodies{comp_}.note_bounded_generic(g); }

    // A method's receiver comes first, which the call didn't list
    const bool    receiver{std::exchange(receiver_first_, false)};
    const auto    outer{std::exchange(binding_receiver_, receiver)};
    const auto    restore{gsl::finally([&] { binding_receiver_ = outer; })};
    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    param_count{params.size()};
    const bool    has_pack{std::ranges::any_of(params, [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body().skip_body();
        return (p.u32_field() & flags::PARAM_PACK) != 0;
    })};
    const bool    has_self{std::ranges::any_of(params, [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body().skip_body();
        return (p.u32_field() & flags::PARAM_SELF) != 0;
    })};
    if (const auto waits{TRY(left_out{*this}.waits(g,
                                                   args,
                                                   {.params   = param_count,
                                                    .has_self = has_self,
                                                    .has_pack = has_pack,
                                                    .receiver = receiver},
                                                   src,
                                                   callee_src,
                                                   env))}) {
        return operand{*waits};
    }
    TRY(left_out{*this}.fill(g, args, has_self, callee_src));
    for (const auto place : params_marked(m, g.func, flags::PARAM_RELEASES)) {
        if (place < args.size() && args[place].written) {
            note_released_argument(*args[place].written);
        }
    }
    const bool left_off{has_pack ? args.size() + 1 < param_count : args.size() < param_count};
    // What the impl leaves unsaid its interface may
    const auto omitted{std::ranges::find_if(args, &call_arg::left_off) - args.begin()};
    const auto promised{left_off || std::cmp_less(omitted, args.size())
                            ? comp::left_out{comp_}.promised(g)
                            : stdx::none};
    const auto by_interface{[&](const auto& holds) {
        return promised && holds(*promised->iface->owner->uir, promised->method.func);
    }};
    const bool known{left_off && (settles_defaults(m, g.func, args.size()) ||
                                  by_interface([&](const auto& from, inst_id func) {
                                      return settles_defaults(from, func, args.size());
                                  }))};
    const bool runs{left_off && !known && fills_defaults(m, g.func, args.size())};
    const bool settled{known || runs};
    const auto listed_first{args.size()};
    const auto asks{[&](const auto& from, inst_id func) {
        return asks_its_place(from, func, static_cast<usize>(omitted), true);
    }};
    if ((settled || std::cmp_less(omitted, args.size())) &&
        (asks(m, g.func) || by_interface(asks))) {
        // One known at compile time is told the place as a value it can read then
        const auto known_place{[&]() -> result<operand> {
            const auto scope{comptime_scope()};
            return entry{*this}.call_location(src);
        }};
        default_place_.emplace(TRY(known_place()));
    }
    if (!settled && (has_pack ? args.size() + 1 < param_count : args.size() != param_count)) {
        TRY(left_out{*this}.check_partly_written(g, args, has_self, callee_src));
        // One called through its type without its receiver needs that as well
        auto       count{counted_arguments(m, g.func)};
        const bool listed{!has_self || args.empty()};
        if (has_self && listed) { ++count.least, ++count.most; }
        return comp_.report(u_,
                            callee_src,
                            sema::error::ARITY_MISMATCH,
                            wrong_count(count, args.size() - (listed ? 0 : 1)));
    }

    const auto placed{gsl::finally([&] { default_place_.reset(); })};
    // What a default does wrong over a stand-in is for the call that leaves it off to answer for
    const bool answers{over_stand_ins && settled && !comp_.check_site_here()};
    const auto asked{answers ? comp_.enter_check_site(check_site{&u_, src, g.name})
                             : comp_.check_site_here()};
    const auto left{gsl::finally([&] {
        if (answers) { DISCARD(comp_.enter_check_site(asked)); }
    })};
    auto       binding{TRY(bind_generic(g, args, src))};
    for (auto& [at, picked] : binding.picked) {
        if (at >= args.size()) { args.resize(at + 1, call_arg{.value = picked}); }
        args[at].value = std::move(picked);
    }

    // Only a type constructor runs over a stand-in; anything else gives what its type says
    if (over_stand_ins) {
        // A `T` passed for a `&T` is borrowed where it lives, with no instance made to say so
        for (usize i{0}; i < args.size() && i < params.size(); ++i) {
            const bool lent{args[i].written && takes_reference(m, params[i]) &&
                            type_of(args[i].value).get_kind() != types::type_kind::REFERENCE};
            if (lent) { note_borrowed_argument(*args[i].written); }
        }
        if (runs) {
            auto& returned{*binding.return_type};
            auto& made{*TRY(comp::generics{comp_}.instance_for(g, std::move(binding)))};
            auto& follows{
                runs ? *TRY(comp::default_args{comp_}.helper_for(made, listed_first, u_, src))
                     : made};
            return bounded_bodies{*this}.follow_defaults(follows, g.name, returned, src);
        }
        auto& type{*binding.return_type};
        if (binding.infers_return) { return stdx::err{stop::POISON}; }
        if (type.get_kind() != types::type_kind::TYPE &&
            !types::is_comptime_numeric(type.get_kind())) {
            if (is_comptime()) { return operand{comp::bounded_bodies{comp_}.unknown_of(type)}; }
            TRY(require_runtime(src));
            return bounded_bodies{*this}.opaque_value(type);
        }
    }

    const bound_call how{
        .src = src, .env = env, .listed_first = listed_first, .runs = runs, .receiver = receiver};
    // An arm a known condition skips runs no call, so it makes no new instance, which a
    // recursion ending on a compile-time argument would otherwise keep making
    auto&         returned{*binding.return_type};
    const operand unmade{comp_.constants().intern(ip::undefined_value{}, returned)};
    const bool    makes_type{returned.get_kind() == types::type_kind::TYPE};
    if (untaken_ > 0 && !makes_type && returned.get_kind() != types::type_kind::AUTO &&
        !comp_.has_instance(binding.key)) {
        return unmade;
    }
    // The types its code names are made, and one that can't be there is unknown
    if (untaken_ > 0 && makes_type) {
        const auto before{comp_.speculate()};
        const auto arms{std::exchange(untaken_, 0)};
        auto       made{call_bound(g, std::move(args), std::move(binding), how)};
        untaken_ = arms;
        if (made) { return made; }
        comp_.abandon(before);
        return unmade;
    }
    return call_bound(g, std::move(args), std::move(binding), how);
}

auto analyzer::call_bound(generic_fn&           g,
                          std::vector<call_arg> args,
                          generic_binding       binding,
                          const bound_call&     how) -> result<operand> {
    const auto& src{how.src};
    // A recursion that ran past the limit has reported it, and any new instance would go on
    if (comp_.growth_of(g).runaway && !comp_.has_instance(binding.key)) {
        return stdx::err{stop::POISON};
    }
    auto& made{*TRY(comp::generics{comp_}.instance_for(g, std::move(binding)))};
    TRY(note_made_at(g, made, src));
    if (calling_) { left_out{*this}.note_settled(*calling_, g, made, args); }
    auto& target{how.runs
                     ? *TRY(comp::default_args{comp_}.helper_for(made, how.listed_first, u_, src))
                     : made};

    // Each argument a parameter's slot takes, with a type parameter's left undefined
    std::vector<operand> values;
    for (usize i{0}; i < target.bindings.size(); ++i) {
        if (how.runs && i >= how.listed_first) { break; }
        const auto& bound{target.bindings[i]};
        if (bound.pack_size) {
            // A `comptime` pack's values are bound in the instance
            if (!bound.has_slot) { break; }
            for (usize j{i}; j < args.size(); ++j) {
                values.emplace_back(std::move(args[j].value));
            }
            break;
        }

        if (!bound.has_slot) { continue; }
        if (bound.value) {
            values.emplace_back(
                comp_.constants().intern(ip::undefined_value{}, builtin(types::type_kind::TYPE)));
            continue;
        }

        // A `T` passed for a `&T` is borrowed where it lives, as if written `&arg`
        const auto slot{values.size()};
        if (args[i].written && slot < target.params.size()) {
            const use_site site{.what      = use_site::kind::ARGUMENT,
                                .arg_index = i + 1 - (how.receiver ? 1 : 0),
                                .callee    = comp_.callee_name(target)};
            if (auto borrowed{TRY(calls{*this}.borrow_argument(
                    *target.params[slot], *args[i].written, site, src))}) {
                note_borrowed_argument(*args[i].written);
                values.emplace_back(std::move(*borrowed));
                continue;
            }
        }
        values.emplace_back(std::move(args[i].value));
    }

    ASSERT(!target.env || how.env, "a capturing local generic is called through its binding");
    call_env_       = how.env;
    receiver_first_ = how.receiver;
    return call_following_poly(target, std::move(values), src, false);
}

auto analyzer::call_following_poly(instance&            target,
                                   std::vector<operand> values,
                                   const source&        src,
                                   bool                 through_member) -> result<operand> {
    // A `mut?` parameter's result takes the mutability of the argument the call passed it
    auto mut{types::mut::POLY};
    for (usize i{0}; i < target.params.size() && i < values.size(); ++i) {
        if (!target.params[i]->is_poly()) { continue; }
        const auto held{types::pointee_of(*target.params[i])};
        const bool reads_only{held && views_read_only(target, *held)};
        mut = reads_only ? types::mut::CONSTANT : type_of(values[i]).get_key().get_mut();
    }

    const auto result{TRY(calls{*this}.call_with(target, std::move(values), src, through_member))};
    return resolve_poly_result(result, mut, src);
}

auto analyzer::matched_type(types::type& declared, const operand& arg, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const bool pattern{declared.get_data().is<types::ctor_pattern>()};
    if (declared.get_kind() == types::type_kind::AUTO && !pattern) { return &inferred_type(arg); }
    if (!holds_auto(declared)) { return &declared; }

    // A read-only `&auto` given a value takes a reference to the value's type
    auto&      given{type_of(arg)};
    const auto reference{declared.get_data().as_opt<types::reference>()};
    if (reference && declared.get_key().get_mut() == types::mut::CONSTANT &&
        given.get_kind() != types::type_kind::REFERENCE &&
        given.get_kind() != types::type_kind::POINTER &&
        !types::is_comptime_numeric(given.get_kind())) {
        if (const auto inner{match_auto(comp_, reference->underlying, given)}) {
            return &comp_.ctx().get_reference(types::mut::CONSTANT, *inner);
        }
    }

    const auto matched{match_auto(comp_, declared, given)};
    if (!matched) {
        // A pattern at the same depth of views says why the instance there doesn't fit
        std::string                why;
        stdx::option<types::type&> want{declared};
        stdx::option<types::type&> have{given};
        while (want && have) {
            if (const auto spelled{want->get_data().as_opt<types::ctor_pattern>()}) {
                if (const auto reason{
                        comp::generics{comp_}.ctor_pattern_mismatch(*spelled, *have)}) {
                    why = fmt::format(" ({})", *reason);
                }
                break;
            }
            want = element_of(*want);
            have = element_of(*have);
        }
        if (is_untyped_literal(arg)) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("A literal has no type of its own for '{}' to take; write "
                            "it, as in `&[_]T{{ ... }}`",
                            comp_.ctx().type_display_name(declared)));
        }
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Argument of type '{}' does not match parameter type '{}'{}",
                        comp_.ctx().type_display_name(type_of(arg)),
                        comp_.ctx().type_display_name(declared),
                        why));
    }

    return &*matched;
}

auto analyzer::pack_element_type(const operand& arg) -> types::type& {
    auto& type{inferred_type(arg)};
    if (type.get_kind() == types::type_kind::COMPTIME_FLOAT) {
        return builtin(types::type_kind::F64);
    }
    const auto known{comptime_value(arg)};
    const auto exact{known && !comp_.constants().is_type(*known) ? int_of(comp_.constants(), *known)
                                                                 : stdx::none};
    if (type.get_kind() != types::type_kind::COMPTIME_INT || !exact) { return type; }

    // An untyped integer takes the first of these that holds it
    auto& ctx{comp_.ctx()};
    for (const auto [bits, is_signed] : {std::pair{32U, true},
                                         std::pair{64U, true},
                                         std::pair{64U, false},
                                         std::pair{128U, true},
                                         std::pair{128U, false}}) {
        auto& candidate{ctx.get_int(static_cast<u16>(bits), is_signed)};
        if (types::comptime_int_fits(*exact, candidate, comp_.ptr_bits())) { return candidate; }
    }

    return type;
}

auto analyzer::callable_mismatch(const types::type& pattern, const operand& arg)
    -> stdx::option<std::string> {
    const auto want{pattern.get_data().as_opt<types::function>()};
    if (!want) { return stdx::none; }

    // A generic is settled by the call inside the body
    if (arg.is<generic_ref>()) { return stdx::none; }

    // A function, closure, or `dyn Fn` value, directly or through `^` / `&`
    auto& given{type_of(arg)};
    auto& callee{types::pointee_of(given).value_or(given)};
    if (comp_.closure_generic(callee)) { return stdx::none; }
    const auto closure{callee.get_data().as_opt<types::closure_t>()};
    const auto have{closure ? closure->signature.get_data().as_opt<types::function>()
                            : callee.get_data().as_opt<types::function>()};
    if (!have) { return std::string{"it is not callable"}; }
    if (have->is_variadic) { return std::string{"it takes C-style variadic arguments"}; }

    const auto skip{have->has_self ? 1UZ : 0UZ};
    const auto have_count{have->params.size() - skip};
    if (have_count != want->params.size()) {
        return fmt::format("it takes {} parameter{}, not {}",
                           have_count,
                           string_utils::plural_suffix(have_count),
                           want->params.size());
    }

    const auto& ctx{comp_.ctx()};
    // An `auto` slot on either side takes anything, a generic closure settled by its calls
    const auto matches{[](const types::type& w, const types::type& h) {
        return w.get_kind() == types::type_kind::AUTO || h.get_kind() == types::type_kind::AUTO ||
               types::is_same_unqualified(w, h);
    }};
    for (usize i{0}; i < want->params.size(); ++i) {
        const auto& have_t{*have->params[i + skip]};
        // The call reads a reference to a reference where the function takes a plain one
        const auto held{types::pointee_of(*want->params[i])};
        const bool reads{held && held->get_kind() == types::type_kind::REFERENCE &&
                         have_t.is_constant() && matches(*held, have_t)};
        if (!reads && !matches(*want->params[i], have_t)) {
            return fmt::format("parameter {} is '{}', not '{}'",
                               i + 1,
                               ctx.type_display_name(have_t),
                               ctx.type_display_name(*want->params[i]));
        }
    }

    if (!matches(want->return_type, have->return_type)) {
        return fmt::format("it returns '{}', not '{}'",
                           ctx.type_display_name(have->return_type),
                           ctx.type_display_name(want->return_type));
    }

    return stdx::none;
}

auto analyzer::check_bound(analyzer&         sig,
                           const impl_bound& bound,
                           types::type&      type,
                           const generic_fn& g,
                           inst_id           param,
                           const call_arg&   arg,
                           const source&     src) -> result<std::vector<held_bound>> {
    const auto&             m{*g.owner->uir};
    auto&                   pointee{element_of(type).value_or(type)};
    std::vector<held_bound> held;
    for (const auto interface_ref : bound.interfaces) {
        // A bound whose speculative read failed is read again, to report why
        TRY(sig.prepare_bound(g.func, interface_ref));
        const auto  interface{TRY(sig.value_of(interface_ref, m.src_of(param)))};
        const auto  index{comptime_value(interface)};
        const auto& pool{comp_.constants()};
        // An `impl Fn(...)` bound takes a callable of exactly that signature
        if (index && pool.is_type(*index) &&
            pool.type_at(*index).get_kind() == types::type_kind::FUNCTION) {
            const auto why{callable_mismatch(pool.type_at(*index), arg.value)};
            if (!why) { continue; }
            record_reader p{m, m.data_of(param).pl.extra};
            const auto    name{p.str_field()};
            const auto    at{arg.written.and_then(as_inst)};
            return comp_.report(u_,
                                at ? src_of(*at) : src,
                                sema::error::UNSATISFIED_BOUND,
                                fmt::format("`{}` does not match `impl Fn` parameter `{}`: {}",
                                            comp_.ctx().type_display_name(type_of(arg.value)),
                                            name,
                                            *why));
        }

        if (!index || !pool.is_type(*index) ||
            !types::is_bound_kind(pool.type_at(*index).get_kind())) {
            return comp_.report(*g.owner,
                                m.src_of(param),
                                sema::error::TYPE_MISMATCH,
                                "an `impl` parameter bound must name an interface");
        }

        auto& iface{pool.type_at(*index)};
        // What may cross threads is asked of the type `impl` stands for, a pointer included
        stdx::option<types::type&> exact;
        if (comp::markers{comp_}.marker_of(iface)) {
            record_reader written{m, m.data_of(param).pl.extra};
            written.skip_str();
            const auto type_body{written.body_field()};
            const bool untyped{type_body.empty() ||
                               written_type(m, type_body) == well_known::auto_type};
            exact = untyped ? type
                            : auto_part(*TRY(sig.pattern_type(type_body, m.src_of(param))), type);
        }
        auto& leaf{exact ? *exact : pointee};
        if (TRY(comp::conformance{comp_}.implements(leaf, iface))) {
            held.emplace_back<held_bound>({.subject = &leaf, .iface = &iface});
            continue;
        }

        // Inside a check, a stand-in falling short is the checked body's to answer for
        const auto stand_in{comp_.checking_bounds()
                                ? comp::bounded_bodies{comp_}.stand_in_within(leaf)
                                : stdx::none};
        if (stand_in) {
            const auto info{comp::bounded_bodies{comp_}.stand_in_of(*stand_in)};
            if (!info || info->dependent) { return stdx::err{stop::POISON}; }
            return bounded_bodies{*this}.exceeds_bounds(
                *stand_in,
                fmt::format("'{}' passes '{}' to '{}', which requires '{}: {}'",
                            info->generic,
                            comp_.ctx().type_display_name(leaf),
                            g.name,
                            comp_.ctx().type_display_name(leaf),
                            comp_.ctx().type_display_name(iface)),
                src);
        }

        record_reader               p{m, m.data_of(param).pl.extra};
        const auto                  name{p.str_field()};
        const auto                  at{arg.written.and_then(as_inst)};
        std::vector<diagnostic_fix> fixes;
        if (auto fix{TRY(comp::impls{comp_}.derive_fix_for(leaf, iface))}) {
            fixes.emplace_back(std::move(*fix));
        }
        // Only a negative impl meets a `!I` bound
        if (const auto never{types::negated_interface(iface)}) {
            if (comp::markers{comp_}.is_copy(*never)) {
                return comp_.report(u_,
                                    at ? src_of(*at) : src,
                                    sema::error::UNSATISFIED_BOUND,
                                    fmt::format("parameter `{}` takes a type that is never "
                                                "copied, and `{}` is copied by any by-value use",
                                                name,
                                                comp_.ctx().type_display_name(leaf)));
            }
            if (comp::markers{comp_}.is_answered(*never)) {
                return comp_.report(u_,
                                    at ? src_of(*at) : src,
                                    sema::error::UNSATISFIED_BOUND,
                                    fmt::format("parameter `{}` takes a type that isn't `{}`, and "
                                                "`{}` is",
                                                name,
                                                comp_.ctx().type_display_name(*never),
                                                comp_.ctx().type_display_name(leaf)));
            }
            return comp_.report(u_,
                                at ? src_of(*at) : src,
                                sema::error::UNSATISFIED_BOUND,
                                fmt::format("parameter `{}` takes a type that never implements "
                                            "`{}`, and no negative impl says that of `{}`",
                                            name,
                                            comp_.ctx().type_display_name(*never),
                                            comp_.ctx().type_display_name(leaf)));
        }
        auto why{TRY(comp::conformance{comp_}.unmet_binding(leaf, iface))};
        if (!why) { why = TRY(comp::markers{comp_}.explained(leaf, iface)); }
        return comp_.report(u_,
                            at ? src_of(*at) : src,
                            sema::error::UNSATISFIED_BOUND,
                            fmt::format("`{}` does not implement `{}` required by parameter `{}`{}",
                                        comp_.ctx().type_display_name(leaf),
                                        comp_.ctx().type_display_name(iface),
                                        name,
                                        why ? fmt::format(": {}", *why) : std::string{}),
                            comp::conformance{comp_}.denial_note(leaf, iface),
                            std::move(fixes));
    }

    return held;
}

auto analyzer::bind_comptime_pack(inst_id param, gsl::span<const ip::index> values) -> void {
    const auto&          pool{comp_.constants()};
    std::vector<operand> elements;
    for (const auto value : values) {
        // An enum literal stays one, to become whatever enum the element is used as
        const auto known{pool.is_type(value)
                             ? stdx::none
                             : stdx::option<const ip::value&>{pool.value_at(value)}};
        const bool literal{known && known->data.is<ip::enum_value>() && known->type &&
                           known->type->get_kind() == types::type_kind::ENUM_LITERAL};
        elements.emplace_back(literal ? operand{enum_literal{.inst = param, .named = value}}
                                      : operand{value});
    }
    values_.insert_or_assign(param, pack_ref{static_cast<u32>(packs_.size())});
    packs_.emplace_back(std::move(elements));
}

auto analyzer::bind_placeholder_pack(inst_id                                      param,
                                     gsl::span<const gsl::not_null<types::type*>> types) -> void {
    std::vector<operand> elements;
    for (const auto type : types) { elements.emplace_back(gir::value{gir::local_id{}, *type}); }
    values_.insert_or_assign(param, pack_ref{static_cast<u32>(packs_.size())});
    packs_.emplace_back(std::move(elements));
}

auto analyzer::bind_comptime_param(inst_id param, ip::index value) -> result<void> {
    const auto& pool{comp_.constants()};
    const bool  aggregate{!pool.is_type(value) &&
                          (pool.value_at(value).data.is<ip::aggregate_value>() ||
                           pool.value_at(value).data.is<ip::union_value>())};
    // Read the value before interning anything, which may move the pool's storage
    const auto known{pool.is_type(value) ? stdx::none
                                         : stdx::option<const ip::value&>{pool.value_at(value)}};
    const auto has_kind{[&](types::type_kind kind) {
        return known && known->type && known->type->get_kind() == kind;
    }};
    const bool string{known && known->data.is<std::string>() && has_kind(types::type_kind::SLICE)};
    const bool literal{known && known->data.is<ip::enum_value>() &&
                       has_kind(types::type_kind::ENUM_LITERAL)};

    // A runtime body builds a compile-time string argument once, on entry
    if (gir_fn_ && string) {
        entry_strings_.insert_or_assign(param, TRY(as_runtime(operand{value}, src_of(param))));
    }

    if (literal) {
        bind(param, enum_literal{.inst = param, .named = value});
        return {};
    }

    // One with no runtime form, like an `Option(comptime_int)`, is only ever its value
    if (!aggregate || holds_types(*pool.value_at(value).type) ||
        types::only_at_comptime(*pool.value_at(value).type)) {
        bind(param, operand{value});
        return {};
    }

    // A runtime body reads a comptime aggregate through a local built on entry
    const auto& src{src_of(param)};
    auto&       type{*comp_.constants().value_at(value).type};
    const auto  built{TRY(materialize(value, src))};
    const auto  slot{spill(built, type, true)};
    bind(param, slot_value{.address = slot.address, .type = &type, .known = value});
    return {};
}

auto generic_source_name(const generic_fn& g) -> std::string {
    if (!g.local_name.empty()) { return std::string{g.local_name}; }
    const auto name{g.owner->uir->string(g.owner->uir->decl_at(g.decl).name)};
    if (g.scope) { return fmt::format("{}.{}", g.scope->name, name); }
    return std::string{name};
}

auto called_name(const generic_fn& g) -> std::string {
    // A method of an impl for any type is named under the impl, which has no name of its own
    const auto name{g.name.contains('#') ? std::string{g.name} : generic_source_name(g)};
    const auto dot{name.rfind('.')};
    return dot == std::string::npos ? name : name.substr(dot + 1);
}

auto takes_reference(const module_t& m, inst_id param) -> bool {
    record_reader p{m, m.data_of(param).pl.extra};
    p.skip_str();
    const auto type{p.body_field()};
    if (type.empty() || m.tag_of(type.back()) != tag::yield) { return false; }
    const auto written{as_inst(m.data_of(type.back()).un.operand)};
    return written && m.tag_of(*written) == tag::ref_type;
}

auto declared_func(const module_t& m, const decl& d) -> stdx::option<inst_id> {
    const auto body{m.body(d.value_body)};
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    auto yielded{as_inst(m.data_of(body.back()).un.operand)};
    if (yielded && m.tag_of(*yielded) == tag::closure) {
        record_reader closure{m, m.data_of(*yielded).pl.extra};
        yielded = as_inst(*closure.ref_field());
    }
    if (!yielded || m.tag_of(*yielded) != tag::func) { return stdx::none; }
    return yielded;
}

auto params_read(const module_t& m, inst_id root, gsl::span<const inst_id> params)
    -> std::vector<usize> {
    std::vector<usize>                    out;
    std::vector<inst_id>                  pending{root};
    ankerl::unordered_dense::set<inst_id> seen;
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (!seen.insert(at).second) { continue; }
        if (const auto param{std::ranges::find(params, at)}; param != params.end()) {
            out.emplace_back(static_cast<usize>(param - params.begin()));
            continue;
        }
        uir::each_operand(
            m,
            at,
            [&](ref r) {
                if (const auto inst{as_inst(r)}) { pending.emplace_back(*inst); }
            },
            [&](gsl::span<const inst_id> body) {
                pending.insert(pending.end(), body.begin(), body.end());
            });
    }
    return out;
}

auto fields_given(const module_t& m, inst_id init) -> std::vector<std::pair<std::string, ref>> {
    std::vector<std::pair<std::string, ref>> out;
    record_reader                            rec{m, m.data_of(init).pl.extra};
    rec.skip_ref();
    const bool typed{m.tag_of(init) == tag::array_lit};
    if (typed) { rec.skip_ref().skip_u32(); }
    if (typed || m.tag_of(init) == tag::init_array) {
        for (const auto value : rec.refs_field()) {
            out.emplace_back(fmt::format("{}", out.size()), value);
        }
        return out;
    }
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto name{rec.str_field()};
        out.emplace_back(name, *rec.ref_field());
    }
    return out;
}

auto params_of(const module_t& m, gsl::span<const inst_id> body) -> std::vector<inst_id> {
    std::vector<inst_id> params;
    for (const auto inst : body) {
        if (m.tag_of(inst) == tag::param) { params.emplace_back(inst); }
    }

    return params;
}

auto is_bodyless(const module_t& m, inst_id func) -> bool {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32();
    return (rec.u32_field() & flags::BODYLESS) != 0;
}

auto conv_of(const module_t& m, inst_id func) -> ast::calling_convention {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body();
    return static_cast<ast::calling_convention>(rec.u32_field());
}

auto comp::generics::make_ctor_pattern(const generic_fn&          g,
                                       gsl::span<const ip::index> args,
                                       stdx::option<ip::index>    ctor) -> types::type& {
    types::key_t key{types::type_kind::AUTO,
                     types::mut::CONSTANT,
                     CTOR_PATTERN_MARKER,
                     g.owner->index,
                     std::to_underlying(g.decl)};
    for (const auto arg : args) { key.imprint(std::to_underlying(arg)); }
    auto& type{*c_.ctx_.pool[key]};
    if (type.get_data().is<types::ctor_pattern>()) { return type; }

    std::vector<std::string> shown;
    for (const auto arg : args) {
        if (c_.constants().is_type(arg)) {
            shown.emplace_back(c_.ctx_.type_display_name(c_.constants().type_at(arg)));
        } else if (const auto n{int_of(c_.constants(), arg)}) {
            shown.emplace_back(n->to_string());
        } else {
            shown.emplace_back(c_.mangle_value(arg));
        }
    }
    const auto held{make_uninit_span<ip::index>(c_.ctx_.arena, args.size())};
    std::ranges::copy(args, held.begin());

    // An argument left off is its parameter's default, read against each instance's own
    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    param_ids{make_uninit_span<u32>(c_.ctx_.arena, params.size())};
    std::ranges::transform(
        params, param_ids.begin(), [](inst_id p) { return std::to_underlying(p); });
    type.resolve<types::ctor_pattern>(
        c_.lasting_name(fmt::format("{}({})", g.name, fmt::join(shown, ", "))),
        g.owner->index,
        std::to_underlying(g.decl),
        held,
        param_ids,
        ctor);
    return type;
}

auto comp::generics::same_argument(ip::index a, ip::index b) -> bool {
    if (a == b) { return true; }
    if (c_.constants().is_type(a) && c_.constants().is_type(b)) {
        return types::is_same_unqualified(c_.constants().type_at(a), c_.constants().type_at(b));
    }
    const auto x{int_of(c_.constants(), a)};
    const auto y{int_of(c_.constants(), b)};
    return x && y && *x == *y;
}

auto comp::generics::pattern_over(types::type& pattern, types::type& element)
    -> stdx::option<types::type&> {
    return fill_auto(c_.ctx_, pattern, element);
}

auto comp::generics::ctor_pattern_mismatch(const types::ctor_pattern& pattern, types::type& given)
    -> stdx::option<std::string> {
    const auto ctor_name{pattern.display.substr(0, pattern.display.find('('))};
    const auto n{c_.nominal_of(given)};
    const auto creator{n ? n->creator : stdx::none};
    if (!creator || creator->owner->index != pattern.owner ||
        std::to_underlying(creator->decl) != pattern.decl ||
        creator->bindings.size() < pattern.args.size()) {
        return fmt::format("it isn't an instance of '{}'", ctor_name);
    }

    const auto shown{[&](ip::index at) {
        if (c_.constants().is_type(at)) {
            return c_.ctx_.type_display_name(c_.constants().type_at(at));
        }
        const auto n{int_of(c_.constants(), at)};
        return n ? n->to_string() : c_.mangle_value(at);
    }};
    for (usize j{0}; j < pattern.args.size(); ++j) {
        const auto want{pattern.args[j]};
        const auto have{creator->bindings[j].value};
        if (!have || want == *have) { continue; }

        // A bare `auto` takes any argument, a value as well as a type
        if (c_.constants().is_type(want) &&
            c_.constants().type_at(want).get_kind() == types::type_kind::AUTO &&
            !c_.constants().type_at(want).get_data().is<types::ctor_pattern>()) {
            continue;
        }

        // A type argument holding `auto` takes any type it fits, and a value argument is written
        // untyped, so it's compared by its value
        const bool pattern_arg{c_.constants().is_type(want) && c_.constants().is_type(*have) &&
                               holds_auto(c_.constants().type_at(want))};
        // Only what `auto` stands for may differ, so what it makes of the argument is the argument
        const auto made{
            pattern_arg
                ? match_auto(c_, c_.constants().type_at(want), c_.constants().type_at(*have))
                : stdx::none};
        const bool fits{
            pattern_arg ? made && types::is_same_unqualified(*made, c_.constants().type_at(*have))
                        : same_argument(want, *have)};
        if (!fits) {
            return fmt::format(
                "its argument {} is '{}', not '{}'", j + 1, shown(*have), shown(want));
        }
    }

    // A defaulted arg the pattern leaves off must be its default for this instance
    if (pattern.args.size() >= creator->bindings.size()) { return stdx::none; }
    const auto& u{*c_.units_[pattern.owner]};
    const auto& m{*u.uir};
    analyzer    defaults{c_, u};
    for (usize j{0}; j < creator->bindings.size() && j < pattern.params.size(); ++j) {
        const inst_id param{pattern.params[j]};
        const auto    have{creator->bindings[j].value};
        if (!have) { return stdx::none; }
        if (j >= pattern.args.size()) {
            record_reader p{m, m.data_of(param).pl.extra};
            p.skip_str().skip_body();
            const auto fallback{p.body_field()};
            if (fallback.empty()) { break; }

            const auto before{c_.speculate()};
            const auto value{defaults.eval_comptime(fallback)};
            const auto known{value ? defaults.comptime_value(*value) : stdx::none};
            c_.abandon(before);
            if (known && !same_argument(*known, *have)) {
                return fmt::format("its argument {} is '{}', not its default '{}'",
                                   j + 1,
                                   shown(*have),
                                   shown(*known));
            }
        }
        defaults.bind(param, operand{*have});
    }
    return stdx::none;
}

auto comp::generics::fits_ctor_pattern(const types::ctor_pattern& pattern, types::type& given)
    -> bool {
    return !ctor_pattern_mismatch(pattern, given);
}

auto analyzer::prepare(inst_id inst) -> result<void> {
    // The text of a string is read where it is used
    if (mod().tag_of(inst) == tag::str) { return {}; }
    values_.insert_or_assign(inst, TRY(analyze_inst(inst)));
    return {};
}

auto analyzer::prepare_bound(inst_id func, ref bound) -> result<void> {
    const auto named{as_inst(bound)};
    if (!named || values_.contains(*named)) { return {}; }

    // What it's made of comes before it, and may be what couldn't be read
    record_reader rec{mod(), mod().data_of(func).pl.extra};
    for (const auto inst : rec.body_field()) {
        if (mod().tag_of(inst) != tag::param && !values_.contains(inst)) { TRY(prepare(inst)); }
        if (inst == *named) { break; }
    }
    return {};
}

auto analyzer::value_of(ref r, const source& src) -> result<operand> { return resolve(r, src); }

auto analyzer::bind(inst_id param, operand value) -> void {
    binds_runtime_ = binds_runtime_ || value.is<gir::value>();
    values_.insert_or_assign(param, std::move(value));
}

} // namespace ghoti::sema::analysis
