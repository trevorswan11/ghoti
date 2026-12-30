#include "tuples.hh"

#include <string>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "init.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/int128.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

auto tuples::resolve_object(ref object_ref, const source& src) -> result<operand> {
    auto       object{TRY(a_.resolve(object_ref, src))};
    const auto inst{as_inst(object_ref)};
    // A call that left its type out has no member to look in
    if (object.is<cast_ref>()) { return a_.concrete(object, src); }
    if (!inst || !a_.is_aggregate_literal(object)) { return object; }

    // The literal has its type from here on, whoever reads it next
    object = TRY(a_.concrete(object, src));
    a_.values_.insert_or_assign(*inst, object);
    return object;
}

auto tuples::indexed_tuple(const operand& object) -> stdx::option<const types::struct_t&> {
    if (object.is<module_ref>() || object.is<pack_ref>() || a_.is_untyped_literal(object)) {
        return stdx::none;
    }
    const auto& type{a_.type_of(object)};
    const auto  referent{type.get_data().as_opt<types::reference>()};
    return types::tuple_of(referent ? referent->underlying : type);
}

auto tuples::tuple_index(const types::struct_t& tuple, ref at_ref, const source& src)
    -> result<usize> {
    const auto value{[&] -> result<operand> {
        const auto scope{a_.comptime_scope()};
        return a_.resolve_value(at_ref, src);
    }()};
    if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
    const auto known{value ? a_.comptime_value(*value) : stdx::none};
    const auto exact{known && !a_.comp_.constants().is_type(*known)
                         ? int_of(a_.comp_.constants(), *known)
                         : stdx::none};
    const auto small{exact ? exact->to_i128() : stdx::none};
    if (!small) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TUPLE_INDEX_NOT_CONST,
                               "A tuple's elements differ in type, so its index must be known at "
                               "compile time");
    }

    const auto count{tuple.fields.size()};
    if (*small < 0 || *small >= static_cast<i128>(count)) {
        const auto node{src.as_opt<ast::node_id>()};
        const auto step{node ? a_.u_.source->ast.get_as_opt<ast::index_expr>(*node) : stdx::none};
        if (step && step->is_destructured) { return stdx::err{stop::POISON}; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TUPLE_INDEX_OUT_OF_RANGE,
                               fmt::format("Tuple index {} is out of range for a tuple of {} "
                                           "element{}",
                                           static_cast<i64>(*small),
                                           count,
                                           count == 1 ? "" : "s"));
    }

    return static_cast<usize>(*small);
}

auto tuples::tuple_slice(const types::struct_t& tuple,
                         ref                    object_ref,
                         subscript_range        range,
                         const source&          src) -> result<operand> {
    const auto len{static_cast<i128>(tuple.fields.size())};
    const auto bound{[&](stdx::option<ref> at, i128 fallback) -> result<i128> {
        if (!at) { return fallback; }
        const auto value{[&] -> result<operand> {
            const auto scope{a_.comptime_scope()};
            return a_.resolve_value(*at, src);
        }()};
        if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
        const auto known{value ? a_.comptime_value(*value) : stdx::none};
        const auto exact{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
        const auto small{exact ? exact->to_i128() : stdx::none};
        if (!small) {
            return a_.comp_.report(
                a_.u_,
                as_inst(*at).transform([&](inst_id i) { return a_.src_of(i); }).value_or(src),
                sema::error::TUPLE_INDEX_NOT_CONST,
                "A tuple's elements differ in type, so the bounds of its slice must be known at "
                "compile time");
        }

        return *small;
    }};

    const auto lo{TRY(bound(range.lo, 0))};
    const auto hi{TRY(bound(range.hi, len)) + (range.inclusive && range.hi ? 1 : 0)};
    if (lo < 0 || hi > len || lo > hi) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TUPLE_INDEX_OUT_OF_RANGE,
                               fmt::format("Tuple slice {}..{} is out of range for a tuple of {} "
                                           "element{}",
                                           static_cast<i64>(lo),
                                           static_cast<i64>(hi),
                                           static_cast<i64>(len),
                                           len == 1 ? "" : "s"));
    }

    std::vector<operand>                     values;
    std::vector<gsl::not_null<types::type*>> types;
    for (auto i{static_cast<usize>(lo)}; i < static_cast<usize>(hi); ++i) {
        values.emplace_back(TRY(a_.field_value(object_ref, tuple.field_names[i], src)));
        types.emplace_back(&tuple.type_at(i));
    }

    auto& picked{*TRY(type_checks{a_}.tuple_type(types, tuple.is_c_abi, src))};
    return initializers{a_}.build_fields(picked, values, src);
}

} // namespace ghoti::sema::analysis
