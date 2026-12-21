#include "concat.hh"

#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/conversions.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace {

// An array's or slice's element type and whether it ends in a sentinel
struct sequence_shape {
    sema::type& elem;
    bool        null_terminated;
};

[[nodiscard]] auto sequence_of(sema::type& t) -> stdx::option<sequence_shape> {
    if (const auto arr{t.get_data().as_opt<sema::types::array>()}) {
        return sequence_shape{.elem = arr->underlying, .null_terminated = arr->null_terminated};
    }

    if (const auto sl{t.get_data().as_opt<sema::types::slice>()}) {
        return sequence_shape{.elem = sl->underlying, .null_terminated = sl->null_terminated};
    }

    return stdx::none;
}

} // namespace

auto concat::analyze_concat(inst_id inst) -> result<operand> {
    const auto& d{a_.mod().data_of(inst)};
    const auto& src{a_.src_of(inst)};
    auto&       ctx{a_.comp_.ctx()};
    auto&       pool{a_.comp_.constants()};
    const auto  lhs{TRY(a_.resolve_value(d.bin.lhs, src))};
    const auto  rhs{TRY(a_.resolve_value(d.bin.rhs, src))};
    auto&       lhs_type{a_.type_of(lhs)};
    auto&       rhs_type{a_.type_of(rhs)};
    const auto  lhs_shape{sequence_of(lhs_type)};
    const auto  rhs_shape{sequence_of(rhs_type)};
    if (!lhs_shape || !rhs_shape) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::CONCAT_REQUIRES_ARRAY_OR_SLICE,
            fmt::format("operator '++' requires two array or slice operands; found '{}' and '{}'",
                        ctx.type_display_name(lhs_type),
                        ctx.type_display_name(rhs_type)));
    }

    if (!sema::is_same_unqualified(lhs_shape->elem, rhs_shape->elem)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::CONCAT_ELEM_TYPE_MISMATCH,
            fmt::format("operator '++' requires matching element types; found '{}' and '{}'",
                        ctx.type_display_name(lhs_shape->elem),
                        ctx.type_display_name(rhs_shape->elem)));
    }

    // A module-level aggregate `const` is known though runtime code reads its global
    const auto known_of{[&](const operand& op) -> stdx::option<ip::index> {
        if (const auto g{op.as_opt<global_const>()}) { return g->value; }
        return a_.comptime_value(op);
    }};
    const auto lhs_known{known_of(lhs)};
    const auto rhs_known{known_of(rhs)};
    if (!lhs_known || !rhs_known) {
        const auto unknown{as_inst(!lhs_known ? d.bin.lhs : d.bin.rhs)};
        return a_.comp_.report(a_.u_,
                               unknown ? a_.src_of(*unknown) : src,
                               sema::error::CONCAT_NOT_FOLDABLE,
                               "operands of '++' must be known at compile time");
    }

    // Reading both before interning, which may move what the pool holds
    const auto lhs_text{known_as<std::string>(pool, *lhs_known)};
    const auto rhs_text{known_as<std::string>(pool, *rhs_known)};
    // Strings join into an array of bytes, not a string
    const auto items_of{[&](ip::index known, const stdx::option<std::string>& text)
                            -> stdx::option<std::vector<stdx::option<ip::index>>> {
        if (text) {
            std::vector<stdx::option<ip::index>> bytes;
            for (const char c : *text) {
                bytes.emplace_back(pool.intern(u64{static_cast<u8>(c)}, lhs_shape->elem));
            }
            return bytes;
        }

        const auto items{pool.value_at(known).data.as_opt<ip::aggregate_value>()};
        if (!items) { return stdx::none; }
        return std::vector<stdx::option<ip::index>>{items->elements};
    }};
    const stdx::option<std::string> lhs_copy{
        lhs_text.transform([](const std::string& s) { return s; })};
    const stdx::option<std::string> rhs_copy{
        rhs_text.transform([](const std::string& s) { return s; })};
    const auto lhs_items{items_of(*lhs_known, lhs_copy)};
    const auto rhs_items{items_of(*rhs_known, rhs_copy)};
    if (!lhs_items || !rhs_items) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "`++` of an undefined value at compile time");
    }

    std::vector<stdx::option<ip::index>> elements{*lhs_items};
    elements.insert(elements.end(), rhs_items->begin(), rhs_items->end());
    auto& type{ctx.get_array(
        sema::types::mut::CONSTANT, rhs_shape->null_terminated, elements.size(), lhs_shape->elem)};

    ip::aggregate_value joined{std::move(elements)};
    // Joined bytes are a string, so they coerce to a slice as a literal does
    if (auto text{a_.known_bytes(joined, lhs_shape->elem)}) {
        return operand{pool.intern(std::move(*text), type)};
    }
    return operand{pool.intern(std::move(joined), type)};
}

} // namespace ghoti::sema::analysis
