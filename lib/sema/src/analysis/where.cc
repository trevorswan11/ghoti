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

#include "conformance.hh"
#include "markers.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

auto dyn_meets(types::type& subject, types::type& iface) -> bool {
    const auto dyn{subject.get_data().as_opt<types::dyn_t>()};
    if (!dyn || &dyn->interface != &types::bound_interface(iface)) { return false; }
    const auto bound{iface.get_data().as_opt<types::bound_t>()};
    if (!bound) { return true; }
    const auto& names{dyn->interface.get_data().as<types::interface_t>().assoc_type_names};
    for (usize i{0}; i < bound->names.size(); ++i) {
        const auto at{std::ranges::find(names, bound->names[i])};
        if (at == names.end()) { return false; }
        const auto index{static_cast<usize>(at - names.begin())};
        if (index >= dyn->assoc_bindings.size() ||
            !types::is_same_unqualified(*dyn->assoc_bindings[index], *bound->types[i])) {
            return false;
        }
    }
    return true;
}

auto where::failed_where_item(gsl::span<const where_check> items)
    -> result<stdx::option<where_failure>> {
    const auto& ctx{a_.comp_.ctx()};
    for (usize i{0}; i < items.size(); ++i) {
        const auto& item{items[i]};
        const auto& at{a_.mod().src_of(item.bound.back())};

        // `(condition)`: a compile-time `bool`
        if (item.subject.empty()) {
            // A `@compileError` there says what the call does wrong
            auto says{[&] -> stdx::option<std::string> {
                const auto before{a_.comp_.speculate()};
                if (a_.eval_comptime(item.bound)) { return stdx::none; }
                auto text{a_.comp_.take_compile_error(before)};
                if (!text) { a_.comp_.abandon(before); }
                return text;
            }()};
            if (says) {
                return stdx::option<where_failure>{
                    where_failure{.index = i, .item = {}, .at = at, .says = std::move(*says)}};
            }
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
        if (!types::is_bound_kind(iface.get_kind())) {
            return a_.comp_.report(
                a_.u_,
                at,
                sema::error::TYPE_MISMATCH,
                fmt::format("`{}` is not an interface; a `where` clause can only "
                            "require interfaces",
                            ctx.type_display_name(iface)));
        }
        for (const auto each : TRY(where_subjects(item.subject, at))) {
            if (auto failure{TRY(unmet_bound(i, *each, iface, at))}) { return failure; }
        }
    }
    return stdx::option<where_failure>{};
}

auto where::held_bounds(gsl::span<const where_check> items) -> result<std::vector<held_bound>> {
    std::vector<held_bound> held;
    for (const auto& item : items) {
        if (item.subject.empty()) { continue; }
        const auto& at{a_.mod().src_of(item.bound.back())};
        auto&       iface{*TRY(a_.eval_type(item.bound, at))};
        for (const auto each : TRY(where_subjects(item.subject, at))) {
            held.emplace_back<held_bound>(
                {.subject = each, .iface = &iface, .written = item.bound});
        }
    }
    return held;
}

auto where::where_subjects(gsl::span<const inst_id> subject, const source& at)
    -> result<std::vector<gsl::not_null<types::type*>>> {
    const auto                               value{TRY(a_.eval_comptime(subject))};
    std::vector<gsl::not_null<types::type*>> out;
    if (const auto pack{value.as_opt<pack_ref>()}) {
        for (const auto& element : a_.packs_[pack->index]) {
            out.emplace_back(TRY(a_.denoted_type(element, at)));
        }
        return out;
    }
    out.emplace_back(TRY(a_.denoted_type(value, at)));
    return out;
}

auto where::unmet_bound(usize index, types::type& subject, types::type& iface, const source& at)
    -> result<stdx::option<where_failure>> {
    const auto& ctx{a_.comp_.ctx()};
    const auto  i{index};
    if (TRY(comp::conformance{a_.comp_}.implements(subject, iface))) {
        return stdx::option<where_failure>{};
    }
    if (dyn_meets(subject, iface)) { return stdx::option<where_failure>{}; }

    // Of everything the bound requires, what the subject has and what it lacks
    std::vector<gsl::not_null<types::type*>> required{&iface};
    for (usize next{0}; next < required.size(); ++next) {
        auto& named{types::bound_interface(*required[next])};
        if (&named != required[next].get()) { required.emplace_back(&named); }
        const auto n{a_.comp_.nominal_of(named)};
        if (!n) { continue; }
        for (const auto& more : comp::conformance{a_.comp_}.requirements_for(*n, subject)) {
            if (!std::ranges::contains(required, gsl::not_null{more.type.get()})) {
                required.emplace_back(more.type);
            }
        }
    }
    stdx::option<types::type&> has;
    stdx::option<types::type&> lacks;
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
    if (const auto never{types::negated_interface(iface)}) {
        // Only a negative impl meets `!I`, so a type with no impl of `I` still falls short
        const bool implemented{TRY(comp::conformance{a_.comp_}.implements(subject, *never))};
        failure.close = comp::markers{a_.comp_}.is_copy(*never)
                            ? fmt::format("'{}' is copied by any by-value use, and only a type "
                                          "that never is meets `!Copy`",
                                          ctx.type_display_name(subject))
                        : implemented
                            ? fmt::format("'{}' implements '{}'",
                                          ctx.type_display_name(subject),
                                          ctx.type_display_name(*never))
                            : fmt::format("no negative impl says '{0}' never implements '{1}'; "
                                          "`impl !{1} for {0} {{}}` would",
                                          ctx.type_display_name(subject),
                                          ctx.type_display_name(*never));
    } else if (const auto why{TRY(comp::conformance{a_.comp_}.unmet_binding(subject, iface))}) {
        failure.close = fmt::format("'{}' implements '{}', but {}",
                                    ctx.type_display_name(subject),
                                    ctx.type_display_name(types::bound_interface(iface)),
                                    *why);
    } else if (auto shape{TRY(comp::markers{a_.comp_}.explained(subject, iface))}) {
        failure.close = std::move(*shape);
    } else if (has && lacks) {
        failure.close = fmt::format("'{}' implements '{}', but not '{}'",
                                    ctx.type_display_name(subject),
                                    ctx.type_display_name(*has),
                                    ctx.type_display_name(*lacks));
    }
    return stdx::option<where_failure>{std::move(failure)};
}

} // namespace ghoti::sema::analysis
