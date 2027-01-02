#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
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

#include "arith.hh"
#include "ast/span.hh"
#include "bounded_bodies.hh"
#include "bounds.hh"
#include "callables.hh"
#include "calls.hh"
#include "conversions.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "frames.hh"
#include "generators.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/semantics.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
#include "iteration.hh"
#include "left_out.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/peer_type.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "support/string_utils.hh"
#include "synthesized.hh"
#include "target/info.hh"
#include "types.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "unwrap.hh"
#include "vectors.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto is_poison(const types::type& t) noexcept -> bool { return t.is_poison(); }

} // namespace

auto int_of(const ip::value& v) -> stdx::option<big_int> {
    return v.data.visit(
        [](i64 x) -> stdx::option<big_int> { return big_int{static_cast<i128>(x)}; },
        [](u64 x) -> stdx::option<big_int> { return big_int{static_cast<u128>(x)}; },
        [](i128 x) -> stdx::option<big_int> { return big_int{x}; },
        [](u128 x) -> stdx::option<big_int> { return big_int{x}; },
        [](const big_int& x) -> stdx::option<big_int> { return x; },
        [](const auto&) -> stdx::option<big_int> { return stdx::none; });
}

auto int_of(const ip::pool& pool, ip::index i) -> stdx::option<big_int> {
    return pool.is_type(i) ? stdx::none : int_of(pool.value_at(i));
}

auto option_payload(const ip::pool& pool, ip::index i) -> stdx::option<ip::index> {
    const auto un{known_as<ip::union_value>(pool, i)};
    if (!un || un->active_field != "some" || un->payload.empty()) { return stdx::none; }
    return un->payload.front();
}

auto analyzer::untyped_takes(const operand& op, const types::type& target) const -> bool {
    using types::type_kind;
    const auto kind{target.get_kind()};
    const auto through_function{[&] {
        // `.name` as a function is the member of the type it returns
        const auto pointee{types::pointee_of(target)};
        const auto signature{(pointee ? *pointee : target).get_data().as_opt<types::function>()};
        if (!signature) { return false; }
        const auto returned{signature->return_type.get_kind()};
        return returned == type_kind::STRUCT || returned == type_kind::UNION ||
               returned == type_kind::ENUM;
    }};

    if (const auto m{op.as_opt<merge_ref>()}) {
        const auto& arrivals{merges_[m->index].arrivals};
        // An inferred cast takes whatever type it meets
        if (std::ranges::any_of(arrivals,
                                [](const incoming& a) { return a.value.is<cast_ref>(); })) {
            return true;
        }
        return std::ranges::all_of(
            arrivals, [&](const incoming& a) { return untyped_takes(a.value, target); });
    }
    if (op.is<cast_ref>()) { return true; }
    if (op.is<slice_literal>()) { return kind == type_kind::SLICE; }
    // A method call waiting for its result type takes any type that picks an impl
    if (const auto call{op.as_opt<implicit_call>()};
        call && mod().tag_of(call->inst) == tag::field_call) {
        return kind != type_kind::AUTO && kind != type_kind::UNDEFINED;
    }
    if (const auto unwrapped{op.as_opt<implicit_unwrap>()};
        unwrapped && mod().tag_of(unwrapped->call) == tag::field_call) {
        return kind != type_kind::AUTO && kind != type_kind::UNDEFINED;
    }
    // An impl may give any type a member of that name
    if (op.is<implicit_call>() || op.is<implicit_unwrap>()) {
        return kind == type_kind::STRUCT || kind == type_kind::UNION || kind == type_kind::ENUM ||
               (types::is_value_type(kind) && !types::is_comptime_numeric(kind));
    }
    if (const auto literal{op.as_opt<enum_literal>()}) {
        // A union's field makes a value only when it holds nothing
        if (const auto ut{target.get_data().as_opt<types::union_t>()}) {
            const auto at{std::ranges::find(ut->field_names, literal_name(*literal))};
            if (at == ut->field_names.end()) { return true; }
            const auto field{ut->type_at_opt(static_cast<usize>(at - ut->field_names.begin()))};
            return !field || field->get_kind() == type_kind::VOID_;
        }
        // A union whose fields aren't resolved yet is checked when the literal converts
        return kind == type_kind::STRUCT || kind == type_kind::UNION || kind == type_kind::ENUM ||
               kind == type_kind::ENUM_LITERAL || through_function();
    }
    if (const auto init{op.as_opt<anon_init>()}) {
        if (mod().tag_of(init->inst) == tag::range) {
            return kind == type_kind::ARRAY || kind == type_kind::SLICE;
        }
        return kind == type_kind::STRUCT || kind == type_kind::UNION || kind == type_kind::ARRAY ||
               kind == type_kind::VECTOR;
    }

    // An untyped number takes a number's type
    return types::is_numeric(kind);
}

auto analyzer::converts(const operand& op, types::type& target, const source& src) -> bool {
    // A read-only `&T` parameter borrows the `T` it is given
    auto&      given{type_of(op)};
    const auto pointee{types::pointee_of(target)};
    if (pointee && target.get_kind() == types::type_kind::REFERENCE && target.is_constant() &&
        !types::pointee_of(given) && types::is_same_unqualified(*pointee, given)) {
        return true;
    }

    return becomes(op, target, src);
}

auto analyzer::becomes(const operand& op, types::type& target, const source& src) -> bool {
    auto&      given{type_of(op)};
    const auto before{comp_.speculate()};
    const auto undone{gsl::finally([&] { comp_.abandon(before); })};
    const auto tried{
        [&] { return coerce_to(op, target, src, {.what = use_site::kind::STORE}).has_value(); }};
    // Which conversions a number has is its type's to say, even where its value is known
    const bool number{types::is_numeric(given.get_kind()) &&
                      !types::is_comptime_numeric(given.get_kind())};
    const bool runtime{op.is<gir::value>()};
    if (!number && !runtime && (!gir_fn_ || is_comptime())) { return tried(); }

    // At runtime only the type matters, so a value of it is converted in a function no one emits
    const operand held{(comptime_value(op) && !number) || op.is<function_ref>() ||
                               op.is<generic_ref>() || op.is<method_set>()
                           ? op
                           : operand{gir::value{gir::local_id{}, given}}};
    return in_scratch(
        [&] { return coerce_to(held, target, src, {.what = use_site::kind::STORE}).has_value(); });
}

auto analyzer::variant_call(types::type&         target,
                            std::string_view     name,
                            gsl::span<const ref> args,
                            const source&        call_src,
                            const source&        name_src) -> result<stdx::option<operand>> {
    const auto& ut{target.get_data().as<types::union_t>()};
    const auto  at{std::ranges::find(ut.field_names, name)};
    if (at == ut.field_names.end()) { return stdx::option<operand>{}; }
    const auto index{static_cast<usize>(at - ut.field_names.begin())};
    const auto shown{comp_.ctx().type_display_name(target)};

    // A declaration of the same name would be called instead, so neither is picked silently
    if (TRY(has_direct_member(target, name))) {
        return comp_.report(
            u_,
            name_src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'.{}(...)' could build the variant '{}' of '{}' or call its "
                        "declaration '{}'; write '.{{ .{} = ... }}' for the "
                        "variant or '{}.{}(...)' for the declaration",
                        name,
                        name,
                        shown,
                        name,
                        name,
                        shown,
                        name));
    }

    auto&      field{ut.type_at(index)};
    const bool holds_nothing{field.get_kind() == types::type_kind::VOID_};
    if (args.size() > 1 || (args.empty() && !holds_nothing)) {
        return comp_.report(u_,
                            call_src,
                            sema::error::ARITY_MISMATCH,
                            fmt::format("The variant '{}' of '{}' holds one value, so '.{}(...)' "
                                        "takes exactly one argument",
                                        name,
                                        shown,
                                        name));
    }
    if (comp_.indexing(u_)) { lsp_index{*this}.note_field(name_src, target, index); }
    if (args.empty()) {
        return stdx::option<operand>{
            TRY(initializers{*this}.union_of(target, index, void_value(), call_src))};
    }

    const auto arg_at{arg_src(call_src, 0).value_or(call_src)};
    const auto given{TRY(resolve_value(args.front(), arg_at))};
    const auto value{TRY(coerce_to(given,
                                   field,
                                   arg_at,
                                   {.what      = use_site::kind::ARGUMENT,
                                    .arg_index = 1,
                                    .callee    = comp_.lasting_name(fmt::format(".{}", name))}))};
    return stdx::option<operand>{TRY(initializers{*this}.union_of(target, index, value, call_src))};
}

auto analyzer::coerce(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    // A pack named as a value is the tuple of its values, which converts like any tuple
    if (const auto pack{op.as_opt<pack_ref>()}) {
        return coerce(TRY(initializers{*this}.pack_tuple(*pack, src)), target, src);
    }
    if (const auto m{op.as_opt<merge_ref>()}) {
        if (!untyped_takes(op, target) && !TRY(merge_wraps(*m, target, src))) { return stdx::none; }
        return operand{TRY(materialize_merge(*m, target, src))};
    }

    // A method several impls give is the one with the function type it is used as
    if (const auto set{op.as_opt<method_set>()}) {
        const auto pointee{types::pointee_of(target)};
        const auto signature{(pointee ? *pointee : target).get_data().as_opt<types::function>()};
        const method_sets sets{*this};
        if (!signature) { return sets.report_unpicked(*set, src); }
        const auto member{TRY(sets.pick_as(*set, *signature, src))};
        return operand{TRY(coerce_to(member, target, src, {.what = use_site::kind::STORE}))};
    }

    // `x.name(args)` waiting for its result type calls the impl that type picks
    if (const auto by_result{op.as_opt<implicit_call>()};
        by_result && mod().tag_of(by_result->inst) == tag::field_call) {
        const auto made{TRY(at_place(by_result->inst, target, [&] {
            return call_by_result(by_result->inst, target, src);
        }))};
        drops{*this}.note_released(by_result->inst);
        return operand{TRY(coerce_to(made, target, src, {.what = use_site::kind::STORE}))};
    }

    // `x.name(args)?` calls the impl whose result unwraps to the type
    if (const auto by_payload{op.as_opt<implicit_unwrap>()};
        by_payload && mod().tag_of(by_payload->call) == tag::field_call) {
        const auto value{TRY(at_place(by_payload->inst, target, [&] -> result<operand> {
            const auto made{TRY(call_by_result(by_payload->call, target, src, true))};
            drops{*this}.note_released(by_payload->call);
            values_.insert_or_assign(by_payload->call, made);
            const auto written{std::exchange(calling_, stdx::none)};
            const auto resume{gsl::finally([&] { calling_ = written; })};
            return unwrap{*this}.unwrap_value(by_payload->inst, made);
        }))};
        return operand{TRY(coerce_to(value, target, src, {.what = use_site::kind::STORE}))};
    }

    // `.name(args)` calls `target`'s member, and `.name(args)?` unwraps what that call returns
    const auto call{op.as_opt<implicit_call>()};
    const auto unwrapped{op.as_opt<implicit_unwrap>()};
    if (call || unwrapped) {
        const auto kind{target.get_kind()};
        const bool declares_members{kind == types::type_kind::STRUCT ||
                                    kind == types::type_kind::UNION ||
                                    kind == types::type_kind::ENUM};
        // Any other type has only the members its impls give it
        const bool is_value{types::is_value_type(kind) && !types::is_comptime_numeric(kind)};
        if (!declares_members && !is_value) { return stdx::none; }

        // The call is reported where it's written, not at the store that typed it
        const auto call_inst{call ? call->inst : unwrapped->call};
        auto       rec{record(call_inst)};
        const auto literal{as_inst(*rec.ref_field())};
        rec.skip_ref();
        const auto  args{rec.refs_field()};
        const auto  name{mod().string(mod().data_of(*literal).str)};
        const auto& call_src{src_of(call_inst)};
        const auto& name_src{src_of(*literal)};
        // An argument waiting for its type is its own call, not the one it is given to
        const auto outer{std::exchange(calling_, call_inst)};
        const auto restore{gsl::finally([&] { calling_ = outer; })};

        // `.tag(x)` builds the variant `tag` of a tagged union, as `.{ .tag = x }` does
        if (kind == types::type_kind::UNION) {
            TRY(comp_.require_fields(u_, src, target));
            if (auto made{TRY(variant_call(target, name, args, call_src, name_src))}) {
                if (unwrapped) {
                    return comp_.report(u_,
                                        call_src,
                                        sema::error::TYPE_MISMATCH,
                                        fmt::format("'.{}(...)' builds a variant of '{}', which "
                                                    "has nothing to unwrap with '?'",
                                                    name,
                                                    comp_.ctx().type_display_name(target)));
                }
                return made;
            }
        }
        const auto result{TRY(
            at_place(call ? call->inst : unwrapped->inst, target, [&] -> analysis::result<operand> {
                const auto member{TRY(bounds{*this}.member_of(target, name, name_src))};
                lsp_index{*this}.note_resolved_member(name_src, member);
                auto result{TRY(calls{*this}.call_operand(member, args, call_src, name_src))};
                drops{*this}.note_released(call_inst);
                // The unwrap reads its operand through the call's instruction
                if (unwrapped) {
                    values_.insert_or_assign(unwrapped->call, result);
                    // What it calls to take the result apart isn't what was written
                    const auto written{std::exchange(calling_, stdx::none)};
                    const auto resume{gsl::finally([&] { calling_ = written; })};
                    result = TRY(unwrap{*this}.unwrap_value(unwrapped->inst, result));
                }
                return result;
            }))};
        return operand{TRY(coerce_to(result, target, src, {.what = use_site::kind::STORE}))};
    }

    if (const auto literal{op.as_opt<enum_literal>()}) {
        // `.name` of a struct or union is its member constant, unless it names a union's field
        const auto name{literal_name(*literal)};
        const auto kind{target.get_kind()};
        if (kind == types::type_kind::ENUM_LITERAL) { return op; }
        // Resolved at `.name`, as `src` may be the receiving decl recorded as the member
        const auto& name_src{src_of(literal->inst)};

        lsp_index{*this}.note_expected(name_src, target);
        // A name the parser recovered without was reported there
        if (name.empty()) { return stdx::err{stop::POISON}; }

        // `.name` as a function is the member of the type it returns
        const auto pointee{types::pointee_of(target)};
        const auto signature{(pointee ? *pointee : target).get_data().as_opt<types::function>()};
        if (const auto returned{signature ? stdx::option<types::type&>{signature->return_type}
                                          : stdx::none};
            returned && (returned->get_kind() == types::type_kind::STRUCT ||
                         returned->get_kind() == types::type_kind::UNION ||
                         returned->get_kind() == types::type_kind::ENUM)) {
            TRY(comp_.require_fields(u_, src, *returned));
            const auto member{TRY(bounds{*this}.member_of(*returned, name, name_src))};
            return operand{TRY(coerce_to(member, target, src, {.what = use_site::kind::STORE}))};
        }

        if (kind == types::type_kind::STRUCT || kind == types::type_kind::UNION) {
            TRY(comp_.require_fields(u_, src, target));
        }

        const auto union_field{[&] {
            const auto ut{target.get_data().as_opt<types::union_t>()};
            return ut && std::ranges::contains(ut->field_names, name);
        }};
        if ((kind == types::type_kind::STRUCT || kind == types::type_kind::UNION) &&
            !union_field()) {
            auto member{TRY(bounds{*this}.member_of(target, name, name_src))};

            // Compile time reads a constant's value rather than its global
            if (const auto g{member.as_opt<global_const>()}; g && is_comptime()) {
                member = operand{g->value};
            }

            return operand{TRY(coerce_to(member, target, src, {.what = use_site::kind::STORE}))};
        }

        // A union's `void` field holds nothing to give it
        if (kind == types::type_kind::UNION) {
            const auto& ut{target.get_data().as<types::union_t>()};
            const auto  at{std::ranges::find(ut.field_names, name)};
            const usize index{static_cast<usize>(at - ut.field_names.begin())};
            if (ut.type_at(index).get_kind() != types::type_kind::VOID_) { return stdx::none; }
            if (comp_.indexing(u_)) { lsp_index{*this}.note_field(name_src, target, index); }
            return operand{TRY(initializers{*this}.union_of(target, index, void_value(), src))};
        }

        // A type with no members has nothing for `.name` to name
        if (types::is_numeric(kind) || kind == types::type_kind::BOOL) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("Can only access inner objects inside of structs, "
                                            "unions, and enums; found '{}'",
                                            comp_.ctx().type_display_name(target)));
        }

        if (target.get_kind() != types::type_kind::ENUM) { return stdx::none; }
        lsp_index{*this}.note_variant(name_src, target, name);
        return enum_constant(target, name, src);
    }

    // A cast's target is the type it is used as, unless that has no width of its own
    if (const auto cast{op.as_opt<cast_ref>()}) {
        if (target.get_kind() == types::type_kind::AUTO ||
            types::is_comptime_numeric(target.get_kind())) {
            return operand{TRY(cast_target_inferred(*cast, stdx::none))};
        }

        return operand{TRY(cast_target_inferred(*cast, target))};
    }

    if (const auto lit{op.as_opt<slice_literal>()}) {
        if (target.is_poison()) { return stdx::err{stop::POISON}; }
        if (target.get_kind() != types::type_kind::SLICE) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("`&.{{ ... }}` makes a slice, not a '{}'",
                                            comp_.ctx().type_display_name(target)));
        }
        return slice_literal_as(*lit, target, src);
    }

    if (const auto init{op.as_opt<anon_init>()}) {
        const auto kind{target.get_kind()};

        // A range value is the array its values fill, which a slice views
        if (mod().tag_of(init->inst) == tag::range) {
            const auto arr{target.get_data().as_opt<types::array>()};
            const auto s{target.get_data().as_opt<types::slice>()};
            if (!arr && !s) { return stdx::none; }
            auto&      elem{arr ? arr->underlying : s->underlying};
            const auto value{TRY(iteration{*this}.range_value(init->inst, elem, src))};
            if (arr) {
                const auto len{comp_.constants()
                                   .value_at(*comptime_value(value))
                                   .data.as<ip::aggregate_value>()
                                   .elements.size()};
                const auto wanted{TRY(known_length(arr->len))};
                if (len != wanted) {
                    return comp_.report(u_,
                                        src,
                                        sema::error::TYPE_MISMATCH,
                                        fmt::format("Expected {} array element{}, found {}",
                                                    wanted,
                                                    string_utils::plural_suffix(wanted),
                                                    len));
                }

                return operand{comp_.constants().intern(
                    comp_.constants().value_at(*comptime_value(value)).data, target)};
            }

            return coerce_to(value, target, src, {.what = use_site::kind::STORE});
        }

        if (kind == types::type_kind::VECTOR) {
            return vectors{*this}.coerce_vector(op, target, target, src);
        }
        if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION &&
            kind != types::type_kind::ARRAY) {
            return stdx::none;
        }

        // `.{ ... }` has a type only once it meets one, which is when hover and hints learn it
        auto value{operand{TRY(initializers{*this}.init_as(init->inst, target, src))}};
        lsp_index{*this}.note_type(init->inst, value);
        return value;
    }

    auto& from{type_of(op)};

    // In a body checked against its bounds, one may say that this converts
    if (comp_.checking_bounds() && !types::is_same_unqualified(from, target) &&
        TRY(comp::conversions{comp_}.promised(from, target))) {
        return bounded_bodies{*this}.opaque_value(target);
    }

    // A reference to a reference is read where a plain one is wanted
    if (const auto held{types::pointee_of(from)};
        held && from.get_kind() == types::type_kind::REFERENCE &&
        held->get_kind() == types::type_kind::REFERENCE &&
        target.get_kind() == types::type_kind::REFERENCE &&
        types::pointee_of(target)->get_kind() != types::type_kind::REFERENCE &&
        (target.is_constant() || !from.is_constant())) {
        // One known only as `undefined` leads to nothing that could be read
        const auto read{TRY(read_through_reference(op, src))};
        if (!types::is_same_unqualified(type_of(read), from)) { return coerce(read, target, src); }
    }

    // A compile-time reference used as a value is what it refers to
    if (from.get_kind() == types::type_kind::REFERENCE &&
        target.get_kind() != types::type_kind::REFERENCE &&
        target.get_kind() != types::type_kind::POINTER) {
        if (const auto referent{TRY(comptime_referent(op, src))}) {
            // A reference to an array views it as a slice, as at runtime
            auto& referent_type{*types::pointee_of(from)};
            if (referent_type.get_kind() == types::type_kind::ARRAY &&
                target.get_kind() == types::type_kind::SLICE) {
                // Writes through a `[]mut` reach the array, where it is in compile-time memory
                const auto view{is_comptime() && !target.is_constant() ? TRY(view_of(op, src))
                                                                       : stdx::none};
                if (view && view->is_mutable) {
                    const auto& arr{referent_type.get_data().as<types::array>()};
                    const auto& slice{target.get_data().as<types::slice>()};
                    if (!types::is_same_unqualified(arr.underlying, slice.underlying) ||
                        (slice.null_terminated && !arr.null_terminated)) {
                        return stdx::none;
                    }
                    const auto made{memory_slice(*view, 0, view->len)};
                    return stdx::option<operand>{operand{comp_.constants().intern(
                        ip::memory_value{
                            comp_.constants().value_at(made).data.as<ip::memory_value>()},
                        target)}};
                }
                return array_to_slice(operand{*referent}, referent_type, target, src);
            }
            return operand{
                TRY(coerce_to(operand{*referent}, target, src, {.what = use_site::kind::STORE}))};
        }
    }

    // A known address of an untyped value points at that value in the target's pointee type
    if (const auto from_pointee{types::pointee_of(from)}, to_pointee{types::pointee_of(target)};
        from_pointee && to_pointee && from.get_kind() == target.get_kind() &&
        types::is_comptime_numeric(from_pointee->get_kind())) {
        if (const auto known{comptime_value(op)}) {
            auto&      pool{comp_.constants()};
            const auto address{known_as<ip::address_value>(pool, *known)};
            if (address && address->pointee.size() == 1 && address->symbol.empty()) {
                const auto pointee{address->pointee.front()};
                const auto converted{TRY(coerce_to(
                    operand{pointee}, *to_pointee, src, {.what = use_site::kind::STORE}))};
                const auto typed{TRY(require_comptime(converted, src))};
                return operand{
                    pool.intern(ip::address_value{.symbol = {}, .pointee = {typed}}, target)};
            }
        }
    }
    if (is_poison(from) || is_poison(target)) { return stdx::err{stop::POISON}; }
    const bool from_view{types::pointee_of(from) || from.get_kind() == types::type_kind::SLICE};
    // The callables behind a view that only reads have only to serve as those it asks for
    const bool reads_as{from_view && from.get_kind() == target.get_kind() && target.is_constant() &&
                        types::serves_as(from, target)};
    if (reads_as || types::is_same_unqualified(from, target)) {
        if (types::may_write_more(from, target)) { return stdx::option<operand>{}; }
        // An array's elements may view memory that must stay read-only in the copy
        if (from.get_kind() == types::type_kind::ARRAY && !types::is_assignable(from, target)) {
            return stdx::option<operand>{};
        }
        // A pointer, reference or slice takes the target's qualifiers
        if (const auto value{op.as_opt<gir::value>()}; value && from_view) {
            return operand{gir::value{value->data, target}};
        }
        if (const auto known{op.as_opt<ip::index>()};
            known && from_view && !comp_.constants().is_type(*known)) {
            auto data{comp_.constants().value_at(*known).data};
            return operand{comp_.constants().intern(std::move(data), target)};
        }
        return op;
    }

    // A function value is one of every type that asks for more or promises less
    const auto fn_from{from.get_data().as_opt<types::function>()};
    const auto fn_target{target.get_data().as_opt<types::function>()};
    if (fn_from && fn_target && fn_from->erased == fn_target->erased &&
        types::is_fn_assignable(from, target)) {
        if (const auto known{op.as_opt<ip::index>()}; known && !comp_.constants().is_type(*known)) {
            auto data{comp_.constants().value_at(*known).data};
            return operand{comp_.constants().intern(std::move(data), target)};
        }
        if (!is_comptime() && (op.is<gir::value>() || op.is<slot_value>())) {
            return operand{gir::value{TRY(as_runtime(op, src)).data, target}};
        }
    }
    if (auto fat{TRY(dyn_objects{*this}.coerce_to_dyn(op, target, src))}) {
        return std::move(*fat);
    }
    // An owner of a value becomes one of the `dyn` it can be
    if (from.get_kind() == types::type_kind::STRUCT &&
        target.get_kind() == types::type_kind::STRUCT) {
        if (auto erased{TRY(dyn_objects{*this}.erase_owner(op, target, src))}) {
            return std::move(*erased);
        }
    }
    if (from.get_kind() == types::type_kind::ENUM && target.get_kind() == types::type_kind::ENUM &&
        types::is_enum_widenable(from, target)) {
        return operand{TRY(synthesized{*this}.widen_enum(op, target, src))};
    }
    // A pointer or slice converts to a smaller alignment, which still holds (#430)
    if (const auto lowered{TRY(lowered_alignment(op, from, target, src))}) { return *lowered; }

    auto&       pool{comp_.constants()};
    const auto& ctx{comp_.ctx()};

    // A union tagged by an enum reads as the variant its active field names
    if (const auto ut{from.get_data().as_opt<types::union_t>()};
        ut && ut->tag_enum && types::is_same_unqualified(*ut->tag_enum, target)) {
        return operand{TRY(union_tag_as_enum(op, from, target, src))};
    }

    // A range capture converts to any integer that holds every value it takes
    if (const auto slot{op.as_opt<slot_value>()};
        slot && slot->range && types::is_integer(target.get_kind()) &&
        types::comptime_int_fits(slot->range->lo, target, comp_.ptr_bits()) &&
        types::comptime_int_fits(slot->range->hi, target, comp_.ptr_bits())) {
        TRY(require_runtime(src));
        const auto value{
            load(place{.address = slot->address, .pointee = slot->type, .is_mutable = false})};
        return operand{
            gir::value{builder_.emit_cast(gir::instruction_kind::INT_CAST, value, target), target}};
    }

    // A sentinel array is its elements and then the sentinel, so `[N:0]T` is a `[N]T` with one more
    if (const auto from_arr{from.get_data().as_opt<types::array>()},
        to_arr{target.get_data().as_opt<types::array>()};
        from_arr && to_arr && from_arr->null_terminated && !to_arr->null_terminated &&
        from_arr->len == to_arr->len &&
        types::is_same_unqualified(from_arr->underlying, to_arr->underlying)) {
        if (const auto known{comptime_value(op)}) {
            auto data{pool.value_at(*known).data};
            // A string's bytes become the plain array's elements
            if (const auto text{data.as_opt<std::string>()}) {
                ip::aggregate_value bytes;
                const std::string   copied{*text};
                for (usize i{0}; i < to_arr->len.known().value_or(0); ++i) {
                    const auto byte{i < copied.size() ? static_cast<u8>(copied[i]) : u8{0}};
                    bytes.elements.emplace_back(pool.intern(u64{byte}, to_arr->underlying));
                }
                return operand{pool.intern(std::move(bytes), target)};
            }
            return operand{pool.intern(std::move(data), target)};
        }
        TRY(require_runtime(src));
        const auto base{TRY(operand_address(op, src))};
        return operand{
            gir::value{builder_.emit_load(gir::value{base.address.data, target}, target), target}};
    }

    // The address of memory holding a `fn` gives a `^fn` the callable held there
    if (types::is_fn_slot_pointer(from) && types::is_nullable_fn(target) &&
        types::is_assignable(from, target)) {
        if (is_comptime()) {
            const auto held{TRY(comptime_deref(op, src))};
            return held ? coerce(*held, target, src) : stdx::option<operand>{};
        }
        const auto at{TRY(pointer_place(op, src))};
        return operand{gir::value{load(at).data, target}};
    }

    // An array (non-comptime) is not an implicit slice: only `arr[..]` or `&arr` views one
    if (from.get_kind() == types::type_kind::ARRAY &&
        target.get_kind() == types::type_kind::SLICE && is_known_text(op)) {
        if (auto sliced{TRY(array_to_slice(op, from, target, src))}) { return std::move(*sliced); }
    }

    // A runtime sentinel slice is a slice of the same elements, laid out the same
    if (const auto from_slice{from.get_data().as_opt<types::slice>()};
        from_slice && from_slice->null_terminated && !comptime_value(op) &&
        target.get_kind() == types::type_kind::SLICE) {
        const auto& to_slice{target.get_data().as<types::slice>()};
        if (!to_slice.null_terminated &&
            types::is_same_unqualified(from_slice->underlying, to_slice.underlying) &&
            (target.is_constant() || !from.is_constant())) {
            // A sentinel slice is laid out like the plain one, so its value passes through as is
            TRY(require_runtime(src));
            return operand{TRY(as_runtime(op, src))};
        }
    }

    // A reference to an array views it as a slice
    if (from.get_kind() == types::type_kind::REFERENCE &&
        target.get_kind() == types::type_kind::SLICE) {
        auto& referent{from.get_data().as<types::reference>().underlying};
        if (referent.get_kind() == types::type_kind::ARRAY &&
            (target.is_constant() || !from.is_constant())) {
            TRY(require_runtime(src));
            return array_as_slice(TRY(as_runtime(op, src)), referent, target, !from.is_constant());
        }
    }

    if (const auto index{comptime_value(op)}) {
        if (pool.is_type(*index)) { return stdx::none; }
        const auto& v{pool.value_at(*index)};
        if (from.get_kind() == types::type_kind::UNDEFINED) {
            // Nothing builds the value, so a type constructor's instance resolves its fields here
            gsl::not_null leaf{&target};
            while (const auto arr{leaf->get_data().as_opt<types::array>()}) {
                leaf = &arr->underlying;
            }
            TRY(comp_.require_fields(u_, src, *leaf));
            return operand{pool.intern(ip::undefined_value{}, target)};
        }

        if (v.data.is<ip::nullptr_value>() && target.get_kind() == types::type_kind::POINTER) {
            // A null `^fn` is both of its words zeroed
            if (types::is_fat_callable(target)) {
                return operand{pool.intern(ip::zero_value{}, target)};
            }
            return operand{pool.intern(ip::nullptr_value{}, target)};
        }

        // A known typed integer is exactly a `comptime_int`
        if (const auto value{int_of(v)}; value &&
                                         target.get_kind() == types::type_kind::COMPTIME_INT &&
                                         types::is_integer(from.get_kind())) {
            return operand{intern_int(pool, *value, target)};
        }

        // An enum's value is its backing integer, but only `@backingInt` reads it as one
        const bool from_enum{from.get_kind() == types::type_kind::ENUM};
        if (const auto value{int_of(v)};
            value && !from_enum && types::is_integer(target.get_kind())) {
            if (!types::comptime_int_fits(*value, target, comp_.ptr_bits())) {
                return comp_.report(u_,
                                    src,
                                    sema::error::LITERAL_OUT_OF_RANGE,
                                    from.get_kind() == types::type_kind::COMPTIME_INT
                                        ? messages::literal_out_of_range(ctx, target)
                                        : messages::value_out_of_range(ctx, *value, target));
            }

            return operand{intern_int(pool, *value, target)};
        }

        // A known integer converts to any float
        const bool to_float{types::is_float(target.get_kind()) ||
                            target.get_kind() == types::type_kind::COMPTIME_FLOAT};
        if (to_float && !from_enum && int_of(v)) {
            const auto format{types::float_format_of(target).value_or(float_format::QUAD)};
            const auto as_float{float_of_int(*int_of(v), format)};
            if (as_float.is_infinite() && from.get_kind() == types::type_kind::COMPTIME_INT) {
                return comp_.report(u_,
                                    src,
                                    sema::error::LITERAL_OUT_OF_RANGE,
                                    fmt::format("literal is out of range for type '{}'",
                                                ctx.type_display_name(target)));
            }
            return operand{gir::value::constant(pool, as_float, target).constant_index()};
        }

        if (const auto f{v.data.as_opt<f128>()};
            f && types::is_float(target.get_kind()) &&
            (from.get_kind() == types::type_kind::COMPTIME_FLOAT ||
             types::is_implicit_widenable(from, target))) {

            const auto known{comptime_value(op)};
            // An untyped literal rounds straight from its digits
            const auto format{types::float_format_of(target)};
            if (const auto digits{known && format &&
                                          from.get_kind() == types::type_kind::COMPTIME_FLOAT
                                      ? comp_.literal_digits_in(*known, *format)
                                      : stdx::none}) {
                return operand{gir::value::constant(pool, *digits, target).constant_index()};
            }

            return operand{gir::value::constant(pool, *f, target).constant_index()};
        }

        // A known sentinel slice is the plain slice of the same elements
        const auto from_slice{from.get_data().as_opt<types::slice>()};
        const auto to_slice{target.get_data().as_opt<types::slice>()};
        const bool held{v.data.is<ip::address_value>() || v.data.is<ip::memory_value>() ||
                        v.data.is<ip::aggregate_value>()};
        if (held && from_slice && to_slice && from_slice->null_terminated &&
            !to_slice->null_terminated &&
            types::is_same_unqualified(from_slice->underlying, to_slice->underlying) &&
            (target.is_constant() || !from.is_constant())) {
            return operand{pool.intern(ip::value_data{v.data}, target)};
        }

        // A string's bytes view as a read-only slice, a sentinel one only from a sentinel string
        if (const auto text{v.data.as_opt<std::string>()};
            text && target.get_kind() == types::type_kind::SLICE && target.is_constant()) {
            const auto& slice{target.get_data().as<types::slice>()};
            const auto  arr{from.get_data().as_opt<types::array>()};
            const auto  bytes{types::as_integer(slice.underlying)};
            if (bytes && bytes->bits == 8 && !bytes->is_signed &&
                (!slice.null_terminated || (arr && arr->null_terminated))) {
                return operand{pool.intern(*text, target)};
            }
        }

        // A known sentinel string is the C string a `^u8` or `^c_char` points at
        if (const auto arr{from.get_data().as_opt<types::array>()};
            arr && arr->null_terminated && v.data.is<std::string>() && target.is_constant()) {
            const auto pointer{target.get_data().as_opt<types::pointer>()};
            const auto byte{pointer ? types::as_integer(pointer->underlying) : stdx::none};
            if (byte && byte->bits == 8 &&
                (!byte->is_signed || byte->c_type == types::c_int_type::CHAR)) {
                const auto at{comptime_value(TRY(comptime_field(*index, "ptr", src)))};
                ASSERT(at, "a known string's `.ptr` is a known address");
                auto address{pool.value_at(*at).data.as<ip::address_value>()};
                return operand{pool.intern(std::move(address), target)};
            }
        }

        return stdx::none;
    }

    // A captured slot's number is read before it widens
    if (op.is<slot_value>() && types::is_numeric(from.get_kind()) &&
        types::is_numeric(target.get_kind()) && types::is_implicit_widenable(from, target)) {
        return coerce(operand{TRY(as_runtime(op, src))}, target, src);
    }

    if (const auto value{op.as_opt<gir::value>()}) {
        // An untyped number read at runtime, as through a global's `&22`, is held as an `i32` or
        // an `f64`, and converts from that, though a float can't become an integer unseen
        const bool untyped_int{from.get_kind() == types::type_kind::COMPTIME_INT};
        if (types::is_comptime_numeric(from.get_kind()) && types::is_numeric(target.get_kind()) &&
            !types::is_comptime_numeric(target.get_kind()) &&
            (untyped_int || types::is_float(target.get_kind()))) {
            TRY(require_runtime(src));
            const auto kind{untyped_int && !types::is_float(target.get_kind())
                                ? gir::instruction_kind::INT_CAST
                                : gir::instruction_kind::WIDEN_CAST};
            return operand{gir::value{builder_.emit_cast(kind, *value, target), target}};
        }
        if (types::is_comptime_numeric(from.get_kind()) && types::is_numeric(target.get_kind()) &&
            !types::is_comptime_numeric(target.get_kind())) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                fmt::format("a '{}' must be known at compile time to become '{}'",
                                            comp_.ctx().type_display_name(from),
                                            comp_.ctx().type_display_name(target)));
        }

        if (types::is_numeric(from.get_kind()) && types::is_numeric(target.get_kind()) &&
            types::is_implicit_widenable(from, target)) {
            TRY(require_runtime(src));
            return operand{gir::value{
                builder_.emit_cast(gir::instruction_kind::WIDEN_CAST, *value, target), target}};
        }

        // A view that only loses mutability or its pointee is the same address, typed as asked
        const auto is_view{[](const types::type& t) {
            const auto kind{t.get_kind()};
            return kind == types::type_kind::POINTER || kind == types::type_kind::REFERENCE ||
                   kind == types::type_kind::SLICE;
        }};
        if (is_view(from) && from.get_kind() == target.get_kind() &&
            types::is_assignable(from, target)) {
            return operand{gir::value{value->data, target}};
        }
    }

    return stdx::none;
}

auto analyzer::lowered_alignment(const operand& op,
                                 types::type&   from,
                                 types::type&   target,
                                 const source&  src) -> result<stdx::option<operand>> {
    // The pointee and alignment of a pointer or slice, and the same view at its own alignment
    auto&      ctx{comp_.ctx()};
    const auto view{
        [&](types::type& t)
            -> stdx::option<
                std::tuple<types::type*, stdx::option<types::alignment>, types::type*>> {
            const auto mut{t.get_key().get_mut()};
            if (const auto p{t.get_data().as_opt<types::pointer>()}) {
                return std::tuple{&p->underlying,
                                  p->alignment,
                                  &ctx.get_pointer_like(*p, mut, p->underlying, stdx::none)};
            }
            if (const auto s{t.get_data().as_opt<types::slice>()}) {
                return std::tuple{&s->underlying,
                                  s->alignment,
                                  &ctx.get_slice(mut, s->null_terminated, s->underlying)};
            }
            return stdx::none;
        }};
    const auto have{view(from)};
    const auto want{view(target)};
    if (!have || !want || from.get_kind() != target.get_kind()) { return stdx::none; }
    const auto [have_pointee, have_align, have_plain]{*have};
    const auto [want_pointee, want_align, want_plain]{*want};
    if (have_align == want_align || !types::is_assignable(*have_plain, *want_plain)) {
        return stdx::none;
    }

    if (TRY(effective_alignment(*want_pointee, want_align, src)) >
        TRY(effective_alignment(*have_pointee, have_align, src))) {
        return stdx::none;
    }

    if (const auto known{comptime_value(op)}) {
        return stdx::option<operand>{
            operand{comp_.constants().intern(comp_.constants().value_at(*known).data, target)}};
    }
    const auto runtime{TRY(as_runtime(op, src))};
    return stdx::option<operand>{operand{gir::value{runtime.data, target}}};
}

auto analyzer::effective_alignment(types::type&                   pointee,
                                   stdx::option<types::alignment> alignment,
                                   const source&                  src) -> result<types::alignment> {
    // Without one it is the pointee's own, which only a sized pointee has
    if (alignment) { return *alignment; }
    TRY(layout_ready(pointee, src));
    return types::make_alignment(gir::align_of(pointee, comp_.ctx().target_info.layout));
}

auto analyzer::array_to_slice(const operand& op,
                              types::type&   from,
                              types::type&   target,
                              const source&  src) -> result<stdx::option<operand>> {
    // A mutable slice would alias the array, which a compile-time slice value can't
    if (const auto known{comptime_value(op)}; known && is_comptime()) {
        if (!target.is_constant()) {
            if (gir_fn_) { return comp_.needs_runtime(u_, src); }
            return comp_.report(u_,
                                src,
                                sema::error::ASSIGNMENT_TO_CONST,
                                "A `[]mut` can't view a known array, which nothing may "
                                "write; declare the array `let mut`");
        }

        return comptime_slice_of(*known, from, target);
    }

    if (!comptime_value(op)) {
        // A global just read is sliced where it lives, not through a copy
        const auto v{op.as_opt<gir::value>()};
        const bool bound{v && std::ranges::any_of(values_, [&](const auto& entry) {
                             const auto held{entry.second.template as_opt<gir::value>()};
                             const auto t{mod().tag_of(entry.first)};
                             return held && *held == *v && (is_binding(t) || t == tag::load);
                         })};
        if (const auto stored{v && !bound ? unload(*builder_.get_segment(), *v, from, true)
                                          : stdx::none}) {
            TRY(require_runtime(src));
            return array_as_slice(*stored, from, target, !is_constant_global(*stored));
        }

        // A slice is as writable as the place it views, never a read-only global's
        const auto base{TRY(operand_address(op, src))};
        return array_as_slice(base.address,
                              from,
                              target,
                              base.is_mutable && !op.is<global_const>() &&
                                  !is_constant_global(base.address));
    }

    // A known array a runtime body slices is built, then copied into a slot of its own
    if (const auto known{comptime_value(op)};
        !comp_.constants().is_type(*known) &&
        known_is<ip::aggregate_value>(comp_.constants(), *known)) {
        const auto built{TRY(as_runtime(op, src))};
        const auto slot{spill(built, from, false)};
        return array_as_slice(slot.address, from, target, true);
    }
    return stdx::option<operand>{};
}

auto analyzer::is_known_text(const operand& op) const -> bool {
    // A module-level string `const` is text too, though runtime code reads its global
    const auto global{op.as_opt<global_const>()};
    const auto known{global ? stdx::option<ip::index>{global->value} : comptime_value(op)};
    if (!known || comp_.constants().is_type(*known)) { return false; }
    return comp_.constants().value_at(*known).data.is<std::string>();
}

auto analyzer::array_as_slice(const gir::value& address,
                              types::type&      from,
                              types::type&      target,
                              bool              writable) -> result<stdx::option<operand>> {
    const auto& arr{from.get_data().as<types::array>()};
    const auto& slice{target.get_data().as<types::slice>()};
    if (!types::is_same_unqualified(arr.underlying, slice.underlying) ||
        (slice.null_terminated && !arr.null_terminated) || (!target.is_constant() && !writable)) {
        return stdx::none;
    }

    // The slice is as writable as the array's place, which the target was checked against
    const auto made{TRY(slice_of_array(address, from))};
    return operand{gir::value{made.data, target}};
}

auto analyzer::known_bytes(const ip::aggregate_value& agg, types::type& elem)
    -> stdx::option<std::string> {
    if (!types::is_same_unqualified(elem, comp_.ctx().get_int(8, false))) { return stdx::none; }
    std::string text;
    for (const auto element : agg.elements) {
        if (!element) { return stdx::none; }
        // An element keeps the width it was written with, as a literal's `i64`
        const auto value{int_of(comp_.constants(), *element)};
        const auto byte{value ? value->to_i128() : stdx::none};
        if (!byte || *byte < 0 || *byte > 0xFF) { return stdx::none; }
        text += static_cast<char>(*byte);
    }

    return text;
}

auto analyzer::comptime_slice_of(ip::index array, types::type& from, types::type& target)
    -> stdx::option<operand> {
    const auto& arr{from.get_data().as<types::array>()};
    const auto& slice{target.get_data().as<types::slice>()};
    if (!types::is_same_unqualified(arr.underlying, slice.underlying) ||
        (slice.null_terminated && !arr.null_terminated) ||
        (!target.is_constant() && from.is_constant())) {
        return stdx::none;
    }

    // A compile-time slice holds its elements
    auto&       pool{comp_.constants()};
    const auto& data{pool.value_at(array).data};
    if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        return operand{pool.intern(ip::aggregate_value{*agg}, target)};
    }

    if (const auto text{data.as_opt<std::string>()}) {
        return operand{pool.intern(std::string{*text}, target)};
    }

    return stdx::none;
}

auto analyzer::slice_literal_as(slice_literal lit, types::type& target, const source& src)
    -> result<operand> {
    // `&.{}` lowers as an empty struct init, but lists no fields either
    auto       rec{record(lit.init)};
    const auto init_tag{mod().tag_of(lit.init)};
    rec.skip_ref();
    const bool empty{init_tag == tag::init_struct && rec.count() == 0};
    if (init_tag != tag::init_array && !empty) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "A `&.{ ... }` slice lists its elements by position, not by field "
                            "names");
    }

    // The elements are constant, but an empty slice has none to write, unless a terminator backs it
    const auto& slice{target.get_data().as<types::slice>()};
    if (!target.is_constant() && (!empty || slice.null_terminated)) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("the elements of `&.{{ ... }}` are constant, so it "
                                        "can't be a '{}'",
                                        comp_.ctx().type_display_name(target)));
    }

    const auto count{empty ? 0
                           : TRY(initializers{*this}.positional_operands(lit.init, src)).size()};
    auto&      elem{slice.underlying};
    auto&      array{
        comp_.ctx().get_array(target.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE,
                              slice.null_terminated,
                              count,
                              elem)};
    if (empty) { return operand{comp_.constants().intern(ip::aggregate_value{}, target)}; }

    // At compile time the slice holds the elements themselves
    if (is_comptime()) {
        const auto value{TRY(initializers{*this}.init_as(lit.init, array, src))};
        const auto known{TRY(require_comptime(value, src))};
        if (const auto slice_value{comptime_slice_of(known, array, target)}) {
            return *slice_value;
        }

        UNREACHABLE("a known array literal is a slice of the array it builds");
    }

    // A known array lives in a hidden read-only global, so the slice may outlive the expression
    const auto before{comp_.speculate()};
    const auto folded{[&] {
        const auto folding{comp_.folding_scope(comp_.folds_for_runtime() || !is_comptime())};
        const auto scope{comptime_scope()};
        return initializers{*this}.init_as(lit.init, array, src);
    }()};
    comp_.abandon(before);

    // Elements with a `mut` field are written, so each evaluation builds its own
    const bool shared{!TRY(comp_.holds_mutable_field(u_, src, array))};
    gir::value address;
    if (const auto known{folded && shared ? comptime_value(*folded) : stdx::option<ip::index>{}}) {
        auto  name{comp_.literal_global_name("slice_lit")};
        auto& global{comp_.gir().add_global(name, array, true, stdx::none, gir::linkage::INTERNAL)};
        global.const_init.emplace(*known);
        address = gir::value{builder_.emit_global_addr(std::move(name), array, true), array};
    } else {
        const auto value{TRY(initializers{*this}.init_as(lit.init, array, src))};
        address = spill(TRY(as_runtime(value, src)), array, false).address;
    }

    const auto decayed{TRY(slice_of_array(address, array))};
    return operand{gir::value{decayed.data, target}};
}

auto analyzer::slice_of_array(const gir::value& address, types::type& from) -> result<gir::value> {
    const auto& arr{from.get_data().as<types::array>()};
    auto&       ctx{comp_.ctx()};
    const auto  mut{from.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE};
    auto&       ptr_type{ctx.get_slot_pointer(mut, arr.underlying)};
    auto&       slice_type{ctx.get_slice(mut, arr.null_terminated, arr.underlying)};
    const auto  elem0{builder_.emit_get_element_ptr(address, {usize_constant(0)}, ptr_type)};
    return assemble_slice(gir::value{elem0, ptr_type}, length_constant(arr.len), slice_type);
}

auto analyzer::assemble_slice(const gir::value& ptr, const gir::value& len, types::type& slice_type)
    -> gir::value {
    auto&      ptr_type{*ptr.type};
    auto&      usize_type{builtin(types::type_kind::USIZE)};
    const auto slot{builder_.emit_alloca(slice_type)};
    const auto ptr_field{builder_.emit_get_element_ptr(
        gir::value{slot, slice_type}, {usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
    builder_.emit_store(gir::value{ptr_field, ptr_type}, ptr).is_initializer = true;
    const auto len_field{builder_.emit_get_element_ptr(
        gir::value{slot, slice_type}, {usize_constant(SLICE_LEN_FIELD)}, usize_type)};
    builder_.emit_store(gir::value{len_field, usize_type}, len).is_initializer = true;
    return gir::value{builder_.emit_load(gir::value{slot, slice_type}, slice_type), slice_type};
}

auto analyzer::comptime_referent(const operand& op, const source& src)
    -> result<stdx::option<ip::index>> {
    if (const auto memory{TRY(memory_place(op, src))}) {
        return comptime_value(load_comptime(*memory));
    }
    const auto known{comptime_value(op)};
    if (!known || comp_.constants().is_type(*known)) { return stdx::none; }
    const auto address{known_as<ip::address_value>(comp_.constants(), *known)};
    if (!address || address->pointee.empty()) { return stdx::none; }
    if (address->pointee.size() == 1) { return address->pointee.front(); }

    // An element's address knows the elements after it too, the first being what it points at
    const auto  pointee{types::pointee_of(type_of(op))};
    const auto& front{*comp_.constants().value_at(address->pointee.front()).type};
    if (!pointee || !types::is_same_unqualified(front, *pointee)) { return stdx::none; }
    return address->pointee.front();
}

auto analyzer::read_through_reference(const operand& op, const source& src) -> result<operand> {
    const auto& type{type_of(op)};
    if (type.get_kind() != types::type_kind::REFERENCE) { return op; }

    // A compile-time reference holds what it refers to, which runtime code reads where it lives
    const bool stored_address{!is_comptime() && !TRY(memory_place(op, src)) && comptime_value(op)};
    if (const auto referent{TRY(comptime_referent(op, src))}; referent && !stored_address) {
        return operand{*referent};
    }
    if (is_comptime()) { return op; }
    auto& referent{*types::pointee_of(type)};
    TRY(type_checks{*this}.check_sized(referent, "read or written through a pointer", src));
    const auto address{TRY(as_runtime(op, src))};
    return operand{
        gir::value{builder_.emit_load(gir::value{address.data, referent}, referent), referent}};
}

auto analyzer::reject_runtime_to_comptime(const operand& op, types::type& target, const source& src)
    -> result<void> {
    // A compile-time number is only ever known, never read from a runtime value
    const auto value{op.as_opt<gir::value>()};
    if (!value || !value->type || !types::is_comptime_numeric(target.get_kind()) || is_comptime() ||
        types::is_comptime_numeric(value->type->get_kind()) ||
        !types::is_numeric(value->type->get_kind())) {
        return {};
    }

    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        fmt::format("a runtime '{}' cannot become '{}'; the value must be known at "
                                    "compile time",
                                    comp_.ctx().type_display_name(*value->type),
                                    comp_.ctx().type_display_name(target)));
}

auto analyzer::wrap_hint(const types::type& from, types::type& target, const source& src)
    -> result<std::string> {
    if (types::is_generic_type(target) || !comp_.nominal_of(target)) { return std::string{}; }
    const auto applied{TRY(unwrap{*this}.prelude_impl(target, "Wrappable", src))};
    const auto output{applied ? TRY(unwrap{*this}.associated_type(*applied, "Output", src))
                              : stdx::none};
    if (!output) { return std::string{}; }
    const auto& ctx{comp_.ctx()};
    return fmt::format("; '{}' wraps a success value of '{}', and '{}' isn't one",
                       ctx.type_display_name(target),
                       ctx.type_display_name(*output),
                       ctx.type_display_name(from));
}

auto analyzer::conversion_hint(types::type&                 from,
                               types::type&                 target,
                               const use_site&              site,
                               const source&                src,
                               std::vector<diagnostic_fix>& fixes) -> result<std::string> {
    if (!types::is_value_type(from.get_kind()) || !types::is_value_type(target.get_kind()) ||
        comp_.checking_bounds()) {
        return std::string{};
    }
    // Nothing is lent to be written to unless the call says so
    if (const auto lent{types::pointee_of(target)};
        lent && target.get_kind() == types::type_kind::REFERENCE &&
        types::is_same_unqualified(*lent, from)) {
        return std::string{target.is_constant() ? "" : "; lend it with `&mut`"};
    }
    const auto before{comp_.speculate()};
    const auto iface{unwrap{*this}.conversion_from(from, src)};
    const auto applied{iface ? comp::impls{comp_}.impl_for(target, **iface)
                             : result<stdx::option<impl_instance&>>{stdx::none}};
    comp_.abandon(before);
    if (!applied || !*applied) { return std::string{}; }

    const auto& tree{u_.source->ast};
    const auto  value{site.written ? site.written : site.from};
    const auto  inst{value.and_then([](ref r) { return as_inst(r); })};
    if (const auto node{inst ? src_of(*inst).as_opt<ast::node_id>() : stdx::none}) {
        const auto [start, end]{ast::expression_span(tree, *node)};
        fixes.emplace_back(diagnostic_fix{
            .title = "Convert it with `.from(...)`",
            .edits = {fix_edit{.span = {start, start}, .replacement = ".from("},
                      fix_edit{.span = {end, end}, .replacement = ")"}},
        });
    }
    return fmt::format("; `.from(...)` converts it, as `{}` has a `From` for it",
                       comp_.ctx().type_display_name(target));
}

auto analyzer::merge_wraps(merge_ref m, types::type& target, const source& src) -> result<bool> {
    if (types::is_generic_type(target) || !comp_.nominal_of(target)) { return false; }
    const auto applied{TRY(unwrap{*this}.prelude_impl(target, "Wrappable", src))};
    const auto output{applied ? TRY(unwrap{*this}.associated_type(*applied, "Output", src))
                              : stdx::none};
    if (!output) { return false; }

    // Each value meeting there either is a `target` already or is one its wrapping takes
    return std::ranges::all_of(merges_[m.index].arrivals, [&](const incoming& a) {
        const auto& type{type_of(a.value)};
        return untyped_takes(a.value, target) || types::is_same_unqualified(type, target) ||
               types::is_same_unqualified(type, *output) ||
               (types::is_comptime_numeric(type.get_kind()) && untyped_takes(a.value, *output));
    });
}

auto analyzer::wrap_success(const operand&  op,
                            types::type&    target,
                            const source&   src,
                            const use_site& site) -> result<stdx::option<operand>> {
    // Only where the type is fixed, never between an operator's operands or into generic code
    const auto kind{target.get_kind()};
    if (kind != types::type_kind::UNION && kind != types::type_kind::STRUCT &&
        kind != types::type_kind::ENUM) {
        return stdx::option<operand>{};
    }
    if (types::is_generic_type(target) || !comp_.nominal_of(target)) {
        return stdx::option<operand>{};
    }
    const auto& from{type_of(op)};
    if (from.is_poison() || types::is_generic_type(from) ||
        types::is_same_unqualified(from, target)) {
        return stdx::option<operand>{};
    }
    (void)site;

    const auto applied{TRY(unwrap{*this}.prelude_impl(target, "Wrappable", src))};
    if (!applied) { return stdx::option<operand>{}; }
    const auto output{TRY(unwrap{*this}.associated_type(*applied, "Output", src))};
    if (!output) { return stdx::option<operand>{}; }
    if (kind != types::type_kind::ENUM) { TRY(comp_.require_fields(u_, src, target)); }

    // A value of another variant's type, as a `Result`'s error, is never wrapped as a success
    if (const auto ut{target.get_data().as_opt<types::union_t>()}) {
        for (usize i{0}; i < ut->field_names.size(); ++i) {
            const auto field{ut->type_at_opt(i)};
            if (field && !types::is_same_unqualified(*field, *output) &&
                types::is_same_unqualified(*field, from)) {
                return stdx::option<operand>{};
            }
        }
    }

    // One level only: the value must be an `Output` as it is, without wrapping it again
    const auto value{TRY(coerce(op, *output, src))};
    if (!value) { return stdx::option<operand>{}; }
    const auto wrapped{TRY(unwrap{*this}.call_impl_method(*applied, "from_output", {*value}, src))};
    return stdx::option<operand>{TRY(coerce(wrapped, target, src)).value_or(wrapped)};
}

auto analyzer::coerce_to(const operand&  op,
                         types::type&    target,
                         const source&   src,
                         const use_site& site) -> result<operand> {
    TRY(reject_runtime_to_comptime(op, target, src));

    // A `[]mut` of an array in compile-time memory views it there, so writes through it reach it

    // A runtime integer converted to another integer type folds when it is known at compile time
    if (const auto value{op.as_opt<gir::value>()};
        value && site.from && !is_comptime() && value->type &&
        types::is_integer(value->type->get_kind()) && types::is_integer(target.get_kind()) &&
        !types::is_same_unqualified(*value->type, target)) {
        if (const auto known{speculated_value(*site.from, src)}) {
            if (auto coerced{TRY(coerce(operand{*known}, target, src))}) {
                return std::move(*coerced);
            }
        }
    }

    // An expression with an untyped side computes in the wider integer type it is used as
    if (const auto value{op.as_opt<gir::value>()};
        value && site.from && site.computes_in_target && value->type &&
        types::is_integer(value->type->get_kind()) && types::is_integer(target.get_kind())) {
        if (const auto widened{TRY(arith{*this}.widened_arithmetic(*site.from, target, src))}) {
            return operand{*widened};
        }
    }

    if (auto coerced{TRY(coerce(op, target, src))}) { return std::move(*coerced); }
    if (const auto wrapped{TRY(wrap_success(op, target, src, site))}) { return *wrapped; }
    const auto& ctx{comp_.ctx()};
    auto&       from{type_of(op)};

    // A type given where a value of a value type belongs
    if (const auto known{comptime_value(op)};
        known && comp_.constants().is_type(*known) && types::is_value_type(target.get_kind())) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_USED_AS_VALUE,
                            fmt::format("'{}' is a type, not a value",
                                        ctx.type_display_name(comp_.constants().type_at(*known))));
    }

    // A reference to a closure is the environment a `dyn Fn` holds
    if (const auto referent{types::pointee_of(from)};
        from.get_kind() == types::type_kind::REFERENCE && !is_comptime() && referent &&
        (comp_.closure_body(*referent) || comp_.closure_generic(*referent))) {
        if (const auto erased{TRY(callables{*this}.as_erased_callable(op, target, src))}) {
            return *erased;
        }
    }

    // A reference is read where a value is wanted
    if (from.get_kind() == types::type_kind::REFERENCE && !is_comptime() &&
        target.get_kind() != types::type_kind::REFERENCE &&
        target.get_kind() != types::type_kind::POINTER) {
        const auto read{TRY(read_through_reference(op, src))};
        // One that may be abandoned, or whose value is never made, copies nothing
        const bool made{!unevaluated_ && comp_.speculations() == checked_within_};
        if (const auto whole{types::pointee_of(from)}; whole && made) {
            implicit_reads_.emplace_back<implicit_read>({.at = src, .type = whole.raw()});
        }
        return coerce_to(read, target, src, site);
    }

    // Functions as values arrive with erased callables and closures
    const auto callable{[](const types::type& t) {
        const auto pointee{types::pointee_of(t)};
        return t.get_kind() == types::type_kind::FUNCTION ||
               t.get_kind() == types::type_kind::CLOSURE ||
               t.get_kind() == types::type_kind::AUTO ||
               (pointee && pointee->get_kind() == types::type_kind::FUNCTION);
    }};

    // A generic function's value holds nothing until it captures
    if (const auto g{op.as_opt<generic_ref>()};
        g && comp_.closure_generic(target).transform([&](const generic_fn& f) {
            return &f == g->fn.get();
        }) == stdx::option<bool>{true}) {
        const auto value{comp_.constants().intern(ip::undefined_value{}, target)};
        if (is_comptime()) { return operand{value}; }
        return operand{constant(value, target)};
    }

    // Only a callable converts to a callable, so anything else is a plain mismatch
    const bool from_callable{callable(from) || op.is<function_ref>() || op.is<generic_ref>()};
    if (from_callable || callable(target)) {
        if (const auto erased{TRY(callables{*this}.as_erased_callable(op, target, src))}) {
            return *erased;
        }
    }
    if (from.get_kind() == types::type_kind::VECTOR ||
        target.get_kind() == types::type_kind::VECTOR) {
        if (const auto converted{TRY(vectors{*this}.coerce_vector(op, from, target, src))}) {
            return *converted;
        }
    }

    // A named-field initializer only builds a struct or union
    if (const auto init{op.as_opt<anon_init>()};
        init && mod().tag_of(init->inst) == tag::init_struct &&
        types::is_value_type(target.get_kind()) && target.get_kind() != types::type_kind::STRUCT &&
        target.get_kind() != types::type_kind::UNION) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("Only struct and union types may be used in initializer "
                                        "expressions; found '{}'",
                                        ctx.type_display_name(target)));
    }

    // A reference written where a pointer belongs is usually a `&` meant as `^`
    if (from.get_kind() == types::type_kind::REFERENCE &&
        target.get_kind() == types::type_kind::POINTER) {
        const auto taken{site.from.and_then([](ref r) { return as_inst(r); })};
        const bool written{is_written_ref(op) || (taken && mod().tag_of(*taken) == tag::ref_of)};
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            written ? "A reference does not implicitly convert to a pointer (did "
                                      "you mean `^` instead of `&`?)"
                                    : "A reference does not implicitly convert to a pointer");
    }
    auto       fixes{TRY(generators{*this}.await_fixes(type_of(op), target, site, src))};
    const auto converts{TRY(conversion_hint(from, target, site, src, fixes))};
    if (auto through{index_through_fix(from, target, site)}) {
        fixes.emplace_back(std::move(*through));
    }
    const auto by_default{left_out{*this}.explain_default(from, target, site.from, fixes)};
    switch (site.what) {
    case use_site::kind::STORE:
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            messages::store_mismatch(ctx, from, target, comp_.ptr_bits()) +
                                (converts.empty() ? TRY(wrap_hint(from, target, src)) : converts),
                            by_default,
                            std::move(fixes));
    case use_site::kind::RETURN:
        return comp_.report(u_,
                            src,
                            sema::error::RETURN_TYPE_MISMATCH,
                            messages::return_mismatch(ctx, from, target, comp_.ptr_bits()) +
                                (converts.empty() ? TRY(wrap_hint(from, target, src)) : converts),
                            by_default,
                            std::move(fixes));
    case use_site::kind::ARGUMENT:
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            messages::argument_mismatch(
                                ctx, site.arg_index, from, target, site.callee, comp_.ptr_bits()) +
                                (converts.empty() ? TRY(wrap_hint(from, target, src)) : converts),
                            by_default,
                            std::move(fixes));
    }

    UNREACHABLE("every use site has a message");
}

auto analyzer::index_through_fix(const types::type& from,
                                 const types::type& target,
                                 const use_site&    site) const -> stdx::option<diagnostic_fix> {
    // Either the value read or the place written may be `p[i]`
    const auto value{site.written ? site.written : site.from};
    for (const auto& [written, wanted] : {std::pair{value, &target}, std::pair{site.into, &from}}) {
        auto at{written.and_then([](ref r) { return as_inst(r); })};
        if (at && mod().tag_of(*at) == tag::load) { at = as_inst(mod().data_of(*at).un.operand); }
        if (!at) { continue; }
        const auto t{mod().tag_of(*at)};
        if (t != tag::elem_val && t != tag::elem_ptr) { continue; }
        const auto  object{t == tag::elem_val ? as_inst(mod().data_of(*at).bin.lhs)
                                              : as_inst(*record(*at).ref_field())};
        const auto  held{object ? type_held(inst_ref(*object)) : stdx::none};
        const auto  pointer{held ? held->get_data().as_opt<types::pointer>() : stdx::none};
        const auto  item{pointer ? element_type_of(pointer->underlying) : stdx::none};
        const bool  fits{item && (types::is_same_unqualified(*item, *wanted) ||
                                  (types::is_integer(item->get_kind()) &&
                                   wanted->get_kind() == types::type_kind::COMPTIME_INT))};
        const auto& tree{u_.source->ast};
        const auto  node{fits ? src_of(*at).as_opt<ast::node_id>() : stdx::none};
        const auto  index{node ? tree.get_as_opt<ast::index_expr>(*node) : stdx::none};
        if (!index) { continue; }
        const ast::node_id object_node{index->array};
        const bool         wrapped{tree.paren_depth_of(object_node) != 0};
        // Parentheses further in would leave the edit inside them
        if (!wrapped && ast::starts_in_parens(tree, object_node)) { continue; }
        const auto [start, end]{ast::expression_span(tree, object_node)};
        return diagnostic_fix{
            .title = "Index what the pointer points to, as `(*p)[i]`",
            .edits = {fix_edit{.span = {start, start}, .replacement = wrapped ? "*(" : "(*"},
                      fix_edit{.span = {end, end}, .replacement = ")"}},
        };
    }
    return stdx::none;
}

auto analyzer::peer_type(gsl::span<const operand>       ops,
                         const source&                  src,
                         stdx::option<std::string_view> what)
    -> result<gsl::not_null<types::type*>> {
    std::vector<sema::peer_operand> peers;
    peers.reserve(ops.size());
    for (const auto& op : ops) {
        auto& t{type_of(op)};
        if (t.is_poison()) { return stdx::err{stop::POISON}; }
        peers.emplace_back<sema::peer_operand>({.type = &t, .is_text = is_known_text(op)});
    }

    auto&      ctx{comp_.ctx()};
    const auto peer{sema::peer_type(ctx, peers)};
    if (!peer) {
        auto message{sema::peer_error_message(ctx, peers, peer.error())};
        if (what) { message = fmt::format("'{}': {}", *what, message); }
        return comp_.report(u_, src, sema::error::NO_PEER_TYPE, std::move(message));
    }

    return *peer;
}

auto analyzer::literal_name(const enum_literal& literal) const -> std::string {
    if (literal.named) {
        return comp_.constants().value_at(*literal.named).data.as<ip::enum_value>().name;
    }

    return std::string{mod().string(mod().data_of(literal.inst).str)};
}

auto analyzer::literal_value(const enum_literal& literal) -> ip::index {
    if (literal.named) { return *literal.named; }
    return comp_.constants().intern(ip::enum_value{.name = literal_name(literal), .value = {}},
                                    builtin(types::type_kind::ENUM_LITERAL));
}

auto analyzer::coerce_known(const operand& op, types::type& target, const source& src)
    -> result<operand> {
    const auto cast{op.as_opt<cast_ref>()};
    if (!cast || !cast->waiting) {
        return coerce_to(op, target, src, {.what = use_site::kind::STORE});
    }
    const auto scope{comptime_scope()};
    return coerce_to(op, target, src, {.what = use_site::kind::STORE});
}

auto analyzer::is_made_for_types() const noexcept -> bool {
    if (!captures_.empty()) { return true; }
    return fn_ &&
           (fn_->from_generic || !fn_->bindings.empty() || (fn_->scope && fn_->scope->in_call) ||
            (fn_->impl && !fn_->impl->params.empty()));
}

auto analyzer::waits_for_type(const operand& op) -> bool {
    const auto cast{op.as_opt<cast_ref>()};
    return (cast && cast->waiting) || op.is<implicit_call>() || op.is<implicit_unwrap>();
}

auto analyzer::waits_within(const operand& op) const -> bool {
    if (waits_for_type(op)) { return true; }
    if (const auto m{op.as_opt<merge_ref>()}) {
        return std::ranges::any_of(merges_[m->index].arrivals,
                                   [&](const incoming& a) { return waits_within(a.value); });
    }
    const auto cast{op.as_opt<cast_ref>()};
    if (!cast || mod().tag_of(cast->inst) == tag::builtin) { return false; }
    bool waits{false};
    uir::each_operand(
        mod(),
        cast->inst,
        [&](ref r) {
            const auto from{as_inst(r)};
            const auto held{from ? values_.find(*from) : values_.end()};
            waits = waits || (held != values_.end() && waits_within(held->second));
        },
        [](auto) {});
    return waits;
}

auto analyzer::settled(const operand& op, const source& src, const stdx::option<inst_id>& from)
    -> result<operand> {
    if (!waits_for_type(op)) {
        if (!waits_within(op)) { return op; }
        auto made{TRY(concrete(op, src))};
        if (!from || !op.is<merge_ref>()) { return made; }
        auto kept{TRY(left_out{*this}.keep_made(*from, made))};
        values_.insert_or_assign(*from, kept);
        return kept;
    }
    // Its defaults may say what the use doesn't, and else this reports what is missing
    if (op.is<cast_ref>()) { return concrete(op, src); }
    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        "Only what a call like this gives picks which impl it calls, and nothing "
                        "here says what that is; name the type with `@as`");
}

auto analyzer::as_condition(const operand& op, const source& src) -> result<operand> {
    if (op.is<implicit_call>() || op.is<implicit_unwrap>()) {
        return coerce_to(op, builtin(types::type_kind::BOOL), src, {.what = use_site::kind::STORE});
    }
    const auto cast{op.as_opt<cast_ref>()};
    if (!cast || !cast->waiting) { return op; }
    return cast_target_inferred(*cast, builtin(types::type_kind::BOOL));
}

auto analyzer::concrete(const operand& op, const source& src) -> result<operand> {
    if (const auto set{op.as_opt<method_set>()}) {
        return method_sets{*this}.report_unpicked(*set, src);
    }
    if (const auto cast{op.as_opt<cast_ref>()}) { return cast_target_inferred(*cast, stdx::none); }
    if (op.is<slice_literal>()) {
        return comp_.report(
            u_, src, sema::error::TYPE_MISMATCH, "`&.{ ... }` needs a slice type to take");
    }
    if (const auto init{op.as_opt<anon_init>()}; init && mod().tag_of(init->inst) == tag::range) {
        return iteration{*this}.range_value(init->inst, stdx::none, src);
    }
    // A `.{ ... }` with no type to take is a tuple, or an anonymous struct when it names its fields
    if (is_aggregate_literal(op)) {
        return initializers{*this}.aggregate_literal(op.as<anon_init>().inst, src);
    }
    // A pack named as a value is the tuple of its values
    if (const auto pack{op.as_opt<pack_ref>()}) {
        return initializers{*this}.pack_tuple(*pack, src);
    }

    if (const auto m{op.as_opt<merge_ref>()}) {
        // A lone untyped arrival, like a block breaking out a range, is that value
        const auto& arrivals{merges_[m->index].arrivals};
        // Branches that wait for a type take what the first one's defaults give
        const auto waits{std::ranges::find_if(
            arrivals, [&](const incoming& a) { return waits_within(a.value); })};
        if (waits != arrivals.end()) {
            const auto first{
                TRY(settle_arrival(*m, static_cast<usize>(waits - arrivals.begin()), src))};
            return operand{TRY(materialize_merge(*m, type_of(first), src))};
        }
        if (arrivals.size() == 1 && is_untyped_literal(arrivals.front().value)) {
            return concrete(arrivals.front().value, src);
        }

        if (is_untyped_literal(arrivals.front().value)) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "Untyped values from more than one branch need a type to take; "
                                "write the result's type");
        }

        auto& untyped{type_of(op)};
        return operand{TRY(materialize_merge(*m, comp_.ctx().default_concrete(untyped), src))};
    }

    auto& t{type_of(op)};
    if (comptime_value(op) && types::is_comptime_numeric(t.get_kind())) {
        auto& target{comp_.ctx().default_concrete(t)};
        if (auto coerced{TRY(coerce(op, target, src))}) { return std::move(*coerced); }
    }

    return op;
}

auto analyzer::global_part(const ip::address_value& address, types::type& type) -> gir::value {
    const auto global{comp_.global_named(address.symbol)};
    ASSERT(global, "an address of a part of a global names the global");

    // Each step indexes the part reached so far, a struct by field and an array by element
    auto* at{&global->type};
    auto  part{builder_.emit_global_addr(address.symbol, *at, type.is_constant())};
    for (const auto step : address.path) {
        auto& next{at->get_kind() == types::type_kind::STRUCT
                       ? at->get_data().as<types::struct_t>().type_at(static_cast<usize>(step))
                       : at->get_data().as<types::array>().underlying};
        part = builder_.emit_get_element_ptr(gir::value{part, *at}, {usize_constant(step)}, next);
        at   = &next;
    }

    const auto slice{type.get_data().as_opt<types::slice>()};
    if (!slice || !address.len) { return gir::value{part, type}; }
    const auto mut{type.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE};
    auto&      ptr_type{comp_.ctx().get_slot_pointer(mut, slice->underlying)};
    return assemble_slice(gir::value{part, ptr_type}, usize_constant(*address.len), type);
}

auto analyzer::stored_pointee(const ip::address_value& address, types::type& type) -> gir::value {
    auto pointee_type{types::pointee_of(type)};
    ASSERT(pointee_type && !address.pointee.empty(), "a known address reaches what it points at");

    // Behind a `^opaque` the value keeps its own type, which is what the hidden global holds
    if (pointee_type->get_kind() == types::type_kind::OPAQUE) {
        pointee_type =
            stdx::option<types::type&>{*comp_.constants().value_at(address.pointee.front()).type};
    }

    // An address of several elements, like a known slice's `.ptr`, points into a hidden array
    if (address.pointee.size() > 1) {
        auto&                                array{comp_.ctx().get_array(
            types::mut::CONSTANT, false, address.pointee.size(), *pointee_type)};
        std::vector<stdx::option<ip::index>> elements{address.pointee.begin(),
                                                      address.pointee.end()};
        auto                                 name{comp_.literal_global_name("ref_lit")};
        auto& global{comp_.gir().add_global(name, array, true, stdx::none, gir::linkage::INTERNAL)};
        global.const_init.emplace(
            comp_.constants().intern(ip::aggregate_value{std::move(elements)}, array));
        return gir::value{builder_.emit_global_addr(std::move(name), type, true), type};
    }

    // A typed value is hoisted into a hidden read-only global
    const auto value{address.pointee.front()};
    if (!types::is_comptime_numeric(pointee_type->get_kind()) &&
        !types::holds_mutable_field(*pointee_type)) {
        auto  name{comp_.literal_global_name("ref_lit")};
        auto& global{
            comp_.gir().add_global(name, *pointee_type, true, stdx::none, gir::linkage::INTERNAL)};
        global.const_init.emplace(value);
        return gir::value{builder_.emit_global_addr(std::move(name), *pointee_type, true), type};
    }

    // An untyped one has no global type, so it is kept in a slot
    const auto slot{spill(constant(value, *pointee_type), *pointee_type, false)};
    return gir::value{builder_.emit_address_of(slot.address, type), type};
}

auto analyzer::as_runtime(const operand& op, const source& src) -> result<gir::value> {
    const auto typed{TRY(concrete(op, src))};
    comp_.reach_again(typed);
    if (const auto value{typed.as_opt<gir::value>()}) { return *value; }
    if (const auto slot{typed.as_opt<slot_value>()}) {
        TRY(require_runtime(src));
        if (slot->origin) { return *slot->origin; }
        return load(place{.address = slot->address, .pointee = slot->type, .is_mutable = false});
    }

    if (const auto global{typed.as_opt<global_const>()}) {
        TRY(require_runtime(src));

        // A vector constant is built in place rather than loaded from its global
        if (types::is_vector(*global->type)) { return materialize(global->value, src); }
        return load(global_place(global->symbol, *global->type, false));
    }

    if (const auto index{comptime_value(typed)}) {
        if (comp_.constants().is_type(*index)) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_USED_AS_VALUE,
                fmt::format("'{}' is a type, not a value",
                            comp_.ctx().type_display_name(comp_.constants().type_at(*index))));
        }

        // Heap memory reaching runtime code becomes read-only globals, which the code reads
        if (comp_.holds_heap_memory(*index)) {
            TRY(require_runtime(src));
            if (comp_.speculating_runtime()) { return comp_.needs_runtime(u_, src); }
            return as_runtime(operand{TRY(freeze_heap(*index, src))}, src);
        }

        const auto& data{comp_.constants().value_at(*index).data};

        // A compile-time `dyn` reaches runtime code as the fat pointer it stands for
        if (const auto dyn{data.as_opt<ip::dyn_value>()};
            dyn && (dyn->object || !dyn->data_symbol.empty())) {
            TRY(require_runtime(src));
            const ip::dyn_value copy{*dyn};
            return dyn_objects{*this}.runtime_dyn(copy, type_of(typed), src);
        }

        if (comp::frames{comp_}.holds_comptime_frame(*index)) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_FRAME_ESCAPES,
                                "A generator or future made at compile time can't reach runtime "
                                "code; finish it there and keep what it gave instead");
        }

        if (data.is<ip::memory_value>()) {
            // A function meant for compile-time calls is checked as runtime code too
            const auto checked{
                fn_ && !is_comptime()
                    ? stdx::option<diagnostic_note>{diagnostic_note{
                          .text = fmt::format("every function is also checked as runtime code; "
                                              "if '{}' runs only at compile time, put this under "
                                              "`if comptime`",
                                              comp_.qualified_name(*fn_)),
                          .at   = stdx::none}}
                    : stdx::none};
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_MUT_ADDRESS_OF,
                                "An address of compile-time memory can't reach runtime code, "
                                "which has no storage for it; copy the value out instead",
                                checked);
        }

        if (data.is<ip::aggregate_value>() || data.is<ip::union_value>()) {
            TRY(require_runtime(src));
            return materialize(*index, src);
        }

        // A global's known address is read where it lives
        if (const auto address{data.as_opt<ip::address_value>()};
            address && !address->symbol.empty()) {
            TRY(require_runtime(src));
            auto& type{type_of(typed)};
            if (!address->path.empty() || address->len) { return global_part(*address, type); }
            const std::string symbol{address->symbol};
            return gir::value{builder_.emit_global_addr(symbol, type, type.is_constant()), type};
        }

        if (const auto address{data.as_opt<ip::address_value>()}) {
            TRY(require_runtime(src));
            return stored_pointee(*address, type_of(typed));
        }

        if (const auto text{data.as_opt<std::string>()};
            text && type_of(typed).get_kind() == types::type_kind::SLICE) {
            TRY(require_runtime(src));
            return string_as_slice(*text, type_of(typed));
        }

        return constant(*index, type_of(typed));
    }

    if (const auto set{typed.as_opt<method_set>()}) {
        return method_sets{*this}.report_unpicked(*set, src);
    }
    if (const auto call{typed.as_opt<implicit_call>()};
        call && mod().tag_of(call->inst) == tag::field_call) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "This method comes from an impl its result type picks, so it needs "
                            "a type to return here");
    }
    if (typed.is<anon_init>() || typed.is<enum_literal>() || typed.is<implicit_call>() ||
        typed.is<implicit_unwrap>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "An untyped `.{ ... }` or `.name` needs a type to take here");
    }

    // A function item's value is its code address, named by its symbol
    if (const auto fn{typed.as_opt<function_ref>()}; fn && !fn->fn->env) {
        TRY(comp::entry{comp_}.reject_tracked_value(*fn->fn, u_, src));
        TRY(where{*this}.require_met(*fn->fn, src));
        TRY(require_runtime(src));
        comp_.request_body(*fn->fn);
        auto& type{*fn->fn->type};
        return constant(comp_.constants().intern(fn->fn->symbol, type), type);
    }

    if (typed.is<pack_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::PACK_USE_OUT_OF_POSITION,
                            "A parameter pack is not a value; use 'rest.len', 'rest[k]', "
                            "'rest...', or an `unroll for` iterable");
    }

    return comp_.report(u_,
                        src,
                        sema::error::TYPE_MISMATCH,
                        "A module, a generic function or a type has no runtime value");
}

auto analyzer::settle_arrival(merge_ref m, usize at, const source& src) -> result<operand> {
    TRY(require_runtime(src));
    const auto arrival{merges_[m.index].arrivals[at]};
    const auto here{builder_.get_segment()};
    const bool was_splicing{builder_.is_splicing()};
    const auto back{gsl::finally([&] {
        builder_.set_segment(*here);
        builder_.set_splice(was_splicing);
    })};

    // The call is made in its own branch, and only once
    builder_.set_segment(*gir_fn_->get_segment(arrival.seg));
    builder_.set_splice(true);
    auto made{TRY(concrete(arrival.value, arrival.src))};
    shift_merge_jump(arrival.seg);
    auto& settled{merges_[m.index].arrivals[at]};
    settled.value = made;
    settled.seg   = builder_.get_segment()->get_id();
    return made;
}

auto analyzer::materialize_merge(merge_ref m, types::type& type, const source& src)
    -> result<gir::value> {
    auto&      pending{merges_[m.index]};
    const auto here{builder_.get_segment()};
    if (pending.materialized && pending.materialized->type &&
        types::is_same_unqualified(*pending.materialized->type, type) && here &&
        here->get_id() == pending.seg) {
        return *pending.materialized;
    }

    TRY(require_runtime(src));

    const auto slot{builder_.emit_alloca_in_entry(type)};
    const auto restore{builder_.get_segment()};
    const bool was_splicing{builder_.is_splicing()};
    {
        const auto back{gsl::finally([&] {
            builder_.set_segment(*restore);
            builder_.set_splice(was_splicing);
        })};

        // Each arm converts where it arrives
        const auto arrivals{pending.arrivals};
        for (const auto& arrival : arrivals) {
            builder_.set_segment(*gir_fn_->get_segment(arrival.seg));
            builder_.set_splice(true);
            const auto stored{
                TRY(coerce_to(arrival.value, type, arrival.src, {.what = use_site::kind::STORE}))};
            const auto value{TRY(as_runtime(stored, arrival.src))};
            builder_.emit_store(slot, value);
            shift_merge_jump(arrival.seg);
        }
    }

    gir::value loaded{builder_.emit_load(slot, type), type};

    // Operators applied to the untyped merge run on it now that it has a type
    const auto ops{merges_[m.index].ops};
    for (const auto& op : ops) {
        const auto other{TRY(coerce_to(op.other, type, src, {.what = use_site::kind::STORE}))};
        const auto ov{TRY(as_runtime(other, src))};
        const auto int_op{
            gir::semantics::int_op_of(op.info.kind, op.info.wrapping, op.info.saturating)};
        const bool checked{int_op && arith{*this}.checks_overflow(*int_op, type)};
        loaded = gir::value{builder_.emit_binary(op.info.kind,
                                                 op.merge_left ? loaded : ov,
                                                 op.merge_left ? ov : loaded,
                                                 type,
                                                 checked,
                                                 op.info.saturating),
                            type};
    }

    auto& done{merges_[m.index]};
    if (builder_.get_segment()->get_id() == done.seg) { done.materialized.emplace(loaded); }
    return loaded;
}

auto analyzer::union_tag_as_enum(const operand& op,
                                 types::type&   union_type,
                                 types::type&   enum_type,
                                 const source&  src) -> result<operand> {
    const auto& ut{union_type.get_data().as<types::union_t>()};
    auto&       pool{comp_.constants()};
    const auto  slot{op.as_opt<slot_value>()};
    if (const auto known{slot && slot->known ? slot->known : comptime_value(op)}) {
        const auto un{known_as<ip::union_value>(pool, *known)};
        if (!un) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                "reading an undefined union's tag at compile time");
        }
        return enum_constant(enum_type, un->active_field, src);
    }

    TRY(require_runtime(src));
    const auto base{TRY(operand_address(op, src))};
    auto&      i32_type{comp_.ctx().get_int(32, true)};
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto tag{active_variant(base.address)};

    // The fields need not list the variants in order, so each tag index maps to its variant
    const gir::value result{builder_.emit_alloca(enum_type), enum_type};
    const auto       merge{new_segment()};
    for (usize i{0}; i < ut.field_names.size(); ++i) {
        const auto hit{new_segment()};
        const auto miss{new_segment()};
        const auto is_field{
            builder_.emit_binary(gir::instruction_kind::EQ,
                                 tag,
                                 constant(pool.intern(static_cast<i64>(i), i32_type), i32_type),
                                 bool_type)};
        builder_.emit_cond_goto(gir::value{is_field, bool_type}, hit, miss);
        switch_to(hit);
        const auto variant{TRY(enum_constant(enum_type, ut.field_names[i], src))};
        builder_.emit_store(result, TRY(as_runtime(variant, src)));
        emit_goto(merge);
        switch_to(miss);
    }

    builder_.emit_unreachable();
    switch_to(merge);
    return operand{gir::value{builder_.emit_load(result, enum_type), enum_type}};
}

} // namespace ghoti::sema::analysis
