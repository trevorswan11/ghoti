#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/region.hh"
#include "module/sema/error.hh"
#include "sema/astgen/internal.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::astgen {

namespace {

// Whether each use of a name lowers to a `t` of its own
[[nodiscard]] constexpr auto made_per_use(tag t) noexcept -> bool {
    return t == tag::decl_val || t == tag::field_val || t == tag::call || t == tag::field_call ||
           t == tag::capture || t == tag::fn_type || t == tag::dyn_type;
}

} // namespace

auto generator::find_region(std::string_view name) const -> stdx::option<region_ref> {
    for (auto scope{region_scopes_.rbegin()}; scope != region_scopes_.rend(); ++scope) {
        const auto& declared{out_.region_scope_at(*scope).declared};
        const auto  found{std::ranges::find(declared, name, &region_decl::name)};
        if (found == declared.end()) { continue; }
        return region_ref{.kind  = region_kind::DECLARED,
                          .scope = *scope,
                          .index = static_cast<u32>(found - declared.begin())};
    }
    return stdx::none;
}

auto generator::open_regions(const std::vector<ast::region_param>& params)
    -> stdx::option<region_scope_id> {
    if (params.empty()) { return stdx::none; }
    region_scope list;
    for (const auto& [region, bounds] : params) {
        if (region.is_static() || region.is_self()) {
            report(region.at,
                   sema::error::RESERVED_REGION,
                   "`'{}` always stands for {}, so a list can't declare it; pick another name",
                   region.name,
                   region.is_static() ? "what lives as long as the program"
                                      : "the memory a value owns");
        }
        const auto earlier{std::ranges::find(list.declared, region.name, &region_decl::name)};
        const auto outer{find_region(region.name)};
        const auto previous{earlier != list.declared.end() ? stdx::option<source_span>{earlier->at}
                            : outer ? stdx::option<source_span>{out_.region_scope_at(outer->scope)
                                                                    .declared[outer->index]
                                                                    .at}
                                    : stdx::none};
        if (previous) {
            report_redeclared(region.at,
                              sema::error::DUPLICATE_REGION,
                              fmt::format("Region `'{}` is already declared", region.name),
                              fmt::format("'{}", region.name),
                              previous->start);
        }
        // One already reported isn't also unused
        list.declared.emplace_back<region_decl>(
            {.name = std::string{region.name}, .at = region.span(), .used = previous.has_value()});
    }
    const auto scope{out_.add_region_scope(std::move(list))};
    region_scopes_.emplace_back(scope);

    // A bound may name a region the list declares after it
    for (usize i{0}; i < params.size(); ++i) {
        std::vector<region_ref> bounds;
        for (const auto& bound : params[i].bounds) {
            if (const auto region{resolve_region(bound, region_use::BOUND)}) {
                bounds.emplace_back(*region);
            }
        }
        out_.region_scope_at_mut(scope).declared[i].bounds = std::move(bounds);
    }
    return scope;
}

auto generator::report_unused_regions(stdx::option<region_scope_id> scope) -> void {
    if (!scope) { return; }
    for (const auto& region : out_.region_scope_at(*scope).declared) {
        if (region.used || region.name == "static" || region.name == "self") { continue; }
        report(region.at.start,
               sema::error::UNUSED_REGION,
               "Region `'{0}` is declared and nothing borrows from it; remove it, or name it where "
               "something does, as in `&'{0} T`",
               region.name);
    }
}

auto generator::may_hold_pointer(gsl::span<const inst_id> type) const -> bool {
    return std::ranges::any_of(type, [&](inst_id inst) {
        switch (out_.tag_of(inst)) {
        case tag::ref_type:
        case tag::slice_type:
        case tag::array_type:
        case tag::int_type:
        case tag::int_value:
        case tag::yield:      return false;
        default:              return true;
        }
    });
}

auto generator::resolve_region(const ast::region_name& region, region_use use)
    -> stdx::option<region_ref> {
    if (region.is_static()) { return region_ref{.kind = region_kind::STATIC, .at = region.span()}; }
    if (region.is_self()) {
        if (in_field_type_ || use == region_use::BOUND) {
            return region_ref{.kind = region_kind::SELF, .at = region.span()};
        }
        report(region.at,
               sema::error::RESERVED_REGION,
               "`'self` is the memory a value owns, which only the type of its field names; "
               "declare a region for this and borrow `self` with it: `&'a self`");
        return stdx::none;
    }
    if (auto found{find_region(region.name)}) {
        found->at                                                          = region.span();
        out_.region_scope_at_mut(found->scope).declared[found->index].used = true;
        return found;
    }
    report(region.at,
           sema::error::UNKNOWN_REGION,
           "Region `'{0}` isn't declared; declare it in a list after the keyword, as in "
           "`fn<'{0}>(...)`, `struct<'{0}>` or `impl<'{0}>`",
           region.name);
    return stdx::none;
}

auto generator::name_regions(ref made, gsl::span<const ast::region_name> regions) -> void {
    std::vector<region_ref> named;
    named.reserve(regions.size());
    for (const auto& region : regions) {
        if (const auto found{resolve_region(region)}) { named.emplace_back(*found); }
    }
    // One that is reported leaves the rest without their places
    const auto inst{as_inst(made)};
    if (inst && named.size() == regions.size()) { out_.set_named_regions(*inst, std::move(named)); }
}

auto generator::given_regions(ref named, gsl::span<const ast::region_name> args, source src)
    -> ref {
    if (args.empty()) { return named; }
    // What was lowered for this use alone can carry them, and a local's value can't
    const auto inst{as_inst(named)};
    const bool own{inst && std::to_underlying(*inst) + 1 == out_.instruction_count() &&
                   made_per_use(out_.tag_of(*inst))};
    const auto made{own ? named : add_un(tag::with_regions, named, 0, std::move(src))};
    name_regions(made, args);
    return made;
}

auto generator::lower_region_bounds(const std::vector<ast::where_item>&   items,
                                    const std::vector<ast::region_param>& own,
                                    bool is_function) -> region_requirements {
    region_requirements needs;
    for (const auto& item : items) {
        std::vector<region_ref> outlived;
        for (const auto& region : item.regions) {
            if (const auto found{resolve_region(region, region_use::BOUND)}) {
                outlived.emplace_back(*found);
            }
        }
        if (!item.region) {
            for (const auto& region : outlived) {
                needs.types.emplace_back<type_bound>(
                    {.subject = out_.add_body(type_body(*item.subject)), .outlives = region});
            }
            continue;
        }

        const auto declared{std::ranges::find_if(own, [&](const ast::region_param& param) {
            return param.region.name == item.region->name;
        })};
        // On a function it asks more than the list does: what the one borrows is kept as long
        if (declared != own.end() && !is_function) {
            sema::diagnostic d{
                fmt::format("`'{0}` is declared by this `impl`, so its bound goes in the list: "
                            "`<'{0}: '{1}>`",
                            item.region->name,
                            item.regions.front().name),
                sema::error::MISPLACED_REGION_BOUND,
                item.region->at};
            if (auto fix{sema::region_bound_fix(mod_, items, item, *declared)}) {
                d.with_fix(std::move(fix->title), std::move(fix->edits), fix->applicability);
            }
            diags_.emplace_back(std::move(d));
            DISCARD(find_region(item.region->name).transform([&](const region_ref& region) {
                out_.region_scope_at_mut(region.scope).declared[region.index].used = true;
                return true;
            }));
            continue;
        }

        const auto subject{resolve_region(*item.region, region_use::BOUND)};
        if (!subject) { continue; }
        for (const auto& region : outlived) {
            needs.regions.emplace_back<region_bound>({.subject = *subject, .outlives = region});
        }
    }
    return needs;
}

} // namespace ghoti::sema::astgen
