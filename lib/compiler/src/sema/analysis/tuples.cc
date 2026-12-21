#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

auto analyzer::resolve_object(ref object_ref, const source& src) -> result<operand> {
    auto       object{TRY(resolve(object_ref, src))};
    const auto inst{as_inst(object_ref)};
    if (!inst || !is_aggregate_literal(object)) { return object; }

    // The literal has its type from here on, whoever reads it next
    object = TRY(concrete(object, src));
    values_.insert_or_assign(*inst, object);
    return object;
}

auto analyzer::indexed_tuple(const operand& object) -> stdx::option<const sema::types::struct_t&> {
    if (object.is<module_ref>() || object.is<pack_ref>() || is_untyped_literal(object)) {
        return stdx::none;
    }
    const auto& type{type_of(object)};
    const auto  referent{type.get_data().as_opt<sema::types::reference>()};
    return sema::tuple_of(referent ? referent->underlying : type);
}

auto analyzer::tuple_index(const sema::types::struct_t& tuple, ref at_ref, const source& src)
    -> result<usize> {
    const auto value{[&]() -> result<operand> {
        const auto scope{comptime_scope()};
        return resolve_value(at_ref, src);
    }()};
    if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
    const auto known{value ? comptime_value(*value) : stdx::none};
    const auto exact{known && !comp_.constants().is_type(*known) ? int_of(comp_.constants(), *known)
                                                                 : stdx::none};
    const auto small{exact ? exact->to_i128() : stdx::none};
    if (!small) {
        return comp_.report(u_,
                            src,
                            sema::error::TUPLE_INDEX_NOT_CONST,
                            "A tuple's elements differ in type, so its index must be known at "
                            "compile time");
    }

    const auto count{tuple.fields.size()};
    if (*small < 0 || *small >= static_cast<i128>(count)) {
        return comp_.report(u_,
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

auto analyzer::tuple_slice(const sema::types::struct_t& tuple,
                           ref                          object_ref,
                           subscript_range              range,
                           const source&                src) -> result<operand> {
    const auto len{static_cast<i128>(tuple.fields.size())};
    const auto bound{[&](stdx::option<ref> at, i128 fallback) -> result<i128> {
        if (!at) { return fallback; }
        const auto value{[&]() -> result<operand> {
            const auto scope{comptime_scope()};
            return resolve_value(*at, src);
        }()};
        if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
        const auto known{value ? comptime_value(*value) : stdx::none};
        const auto exact{known ? int_of(comp_.constants(), *known) : stdx::none};
        const auto small{exact ? exact->to_i128() : stdx::none};
        if (!small) {
            return comp_.report(
                u_,
                as_inst(*at).transform([&](inst_id i) { return src_of(i); }).value_or(src),
                sema::error::TUPLE_INDEX_NOT_CONST,
                "A tuple's elements differ in type, so the bounds of its slice must be known at "
                "compile time");
        }

        return *small;
    }};

    const auto lo{TRY(bound(range.lo, 0))};
    const auto hi{TRY(bound(range.hi, len)) + (range.inclusive && range.hi ? 1 : 0)};
    if (lo < 0 || hi > len || lo > hi) {
        return comp_.report(u_,
                            src,
                            sema::error::TUPLE_INDEX_OUT_OF_RANGE,
                            fmt::format("Tuple slice {}..{} is out of range for a tuple of {} "
                                        "element{}",
                                        static_cast<i64>(lo),
                                        static_cast<i64>(hi),
                                        static_cast<i64>(len),
                                        len == 1 ? "" : "s"));
    }

    std::vector<operand>                    values;
    std::vector<gsl::not_null<sema::type*>> types;
    for (auto i{static_cast<usize>(lo)}; i < static_cast<usize>(hi); ++i) {
        values.emplace_back(TRY(field_value(object_ref, tuple.field_names[i], src)));
        types.emplace_back(&tuple.type_at(i));
    }

    auto& picked{*TRY(tuple_type(types, tuple.is_c_abi, src))};
    return build_fields(picked, values, src);
}

} // namespace ghoti::sema::analysis
