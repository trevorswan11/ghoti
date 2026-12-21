#include "where.hh"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/conversions.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/uir/uir.hh"
#include "conformance.hh"

namespace ghoti::sema::analysis {

auto dyn_meets(sema::type& subject, sema::type& iface) -> bool {
    const auto dyn{subject.get_data().as_opt<sema::types::dyn_t>()};
    if (!dyn || &dyn->interface != &sema::bound_interface(iface)) { return false; }
    const auto bound{iface.get_data().as_opt<sema::types::bound_t>()};
    if (!bound) { return true; }
    const auto& names{dyn->interface.get_data().as<sema::types::interface_t>().assoc_type_names};
    for (usize i{0}; i < bound->names.size(); ++i) {
        const auto at{std::ranges::find(names, bound->names[i])};
        if (at == names.end()) { return false; }
        const auto index{static_cast<usize>(at - names.begin())};
        if (index >= dyn->assoc_bindings.size() ||
            !sema::is_same_unqualified(*dyn->assoc_bindings[index], *bound->types[i])) {
            return false;
        }
    }
    return true;
}

auto where::failed_where_item(gsl::span<const where_check> items)
    -> result<stdx::option<where_failure>> {
    auto& ctx{a_.comp_.ctx()};
    for (usize i{0}; i < items.size(); ++i) {
        const auto& item{items[i]};
        const auto& at{a_.mod().src_of(item.bound.back())};

        // `(condition)`: a compile-time `bool`
        if (item.subject.empty()) {
            const auto value{TRY(a_.eval_comptime(item.bound))};
            const auto known{a_.comptime_value(value)};
            const auto holds{known ? known_as<bool>(a_.comp_.constants(), *known) : stdx::none};
            if (!holds) {
                return a_.comp_.report(
                    a_.u_,
                    at,
                    sema::error::TYPE_MISMATCH,
                    "A `where` condition must be a `bool` known at compile time");
            }
            if (!*holds) {
                return stdx::option<where_failure>{
                    where_failure{.index = i, .item = "its `where` condition", .at = at}};
            }
            continue;
        }

        // `Type: Interface`, and `Ts...: Interface` for every element of a pack
        auto& iface{*TRY(a_.eval_type(item.bound, at))};
        if (!sema::is_bound_kind(iface.get_kind())) {
            return a_.comp_.report(
                a_.u_,
                at,
                sema::error::TYPE_MISMATCH,
                fmt::format("`{}` is not an interface; a `where` clause can only "
                            "require interfaces",
                            ctx.type_display_name(iface)));
        }
        for (const auto each : TRY(where_subjects(item.subject, at))) {
            if (const auto failure{TRY(unmet_bound(i, *each, iface, at))}) { return failure; }
        }
        continue;
    }
    return stdx::option<where_failure>{};
}

auto where::where_subjects(gsl::span<const inst_id> subject, const source& at)
    -> result<std::vector<gsl::not_null<sema::type*>>> {
    const auto                              value{TRY(a_.eval_comptime(subject))};
    std::vector<gsl::not_null<sema::type*>> out;
    if (const auto pack{value.as_opt<pack_ref>()}) {
        for (const auto& element : a_.packs_[pack->index]) {
            out.emplace_back(TRY(a_.denoted_type(element, at)));
        }
        return out;
    }
    out.emplace_back(TRY(a_.denoted_type(value, at)));
    return out;
}

auto where::unmet_bound(usize index, sema::type& subject, sema::type& iface, const source& at)
    -> result<stdx::option<where_failure>> {
    auto&      ctx{a_.comp_.ctx()};
    const auto i{index};
    if (TRY(comp::conformance{a_.comp_}.implements(subject, iface))) {
        return stdx::option<where_failure>{};
    }
    if (dyn_meets(subject, iface)) { return stdx::option<where_failure>{}; }

    // Of everything the bound requires, what the subject has and what it lacks
    std::vector<gsl::not_null<sema::type*>> required{&iface};
    for (usize next{0}; next < required.size(); ++next) {
        auto& named{sema::bound_interface(*required[next])};
        if (&named != required[next].get()) { required.emplace_back(&named); }
        const auto n{a_.comp_.nominal_of(named)};
        if (!n) { continue; }
        for (const auto& more : comp::conformance{a_.comp_}.interface_requirements(*n)) {
            if (!std::ranges::contains(required, gsl::not_null{more.type.get()})) {
                required.emplace_back(more.type);
            }
        }
    }
    stdx::option<sema::type&> has;
    stdx::option<sema::type&> lacks;
    for (const auto candidate : required) {
        const bool implemented{TRY(comp::conformance{a_.comp_}.implements(subject, *candidate))};
        if (implemented && !has) { has = *candidate; }
        if (!implemented && candidate.get() != &iface && !lacks) { lacks = *candidate; }
    }

    where_failure failure{
        .index = i,
        .item =
            fmt::format("'{}: {}'", ctx.type_display_name(subject), ctx.type_display_name(iface)),
        .at      = at,
        .close   = stdx::none,
        .subject = subject,
    };
    if (const auto why{TRY(comp::conformance{a_.comp_}.unmet_binding(subject, iface))}) {
        failure.close = fmt::format("'{}' implements '{}', but {}",
                                    ctx.type_display_name(subject),
                                    ctx.type_display_name(sema::bound_interface(iface)),
                                    *why);
    } else if (has && lacks) {
        failure.close = fmt::format("'{}' implements '{}', but not '{}'",
                                    ctx.type_display_name(subject),
                                    ctx.type_display_name(*has),
                                    ctx.type_display_name(*lacks));
    }
    return stdx::option<where_failure>{std::move(failure)};
}

} // namespace ghoti::sema::analysis
