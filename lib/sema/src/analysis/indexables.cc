#include "indexables.hh"

#include <string>
#include <utility>

#include <fmt/format.h>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>

#include "conformance.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "types/aggregates.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

auto indexables::owner_of(types::type& type, const source& src)
    -> result<stdx::option<types::type&>> {
    auto& owner{type.get_kind() == types::type_kind::REFERENCE ? *types::pointee_of(type) : type};
    // Only a type someone declares has an impl to go through, so plain indexing never asks
    switch (owner.get_kind()) {
    case types::type_kind::STRUCT:
    case types::type_kind::UNION:
    case types::type_kind::ENUM:
    case types::type_kind::STAND_IN: break;
    default:                         return stdx::option<types::type&>{};
    }
    if (types::tuple_of(owner)) { return stdx::option<types::type&>{}; }
    auto& iface{*TRY(a_.comp_.prelude_type("Indexable", a_.u_, src))};
    return TRY(comp::conformance{a_.comp_}.implements(owner, iface))
               ? stdx::option<types::type&>{owner}
               : stdx::option<types::type&>{};
}

auto indexables::view_of(ref object, inst_id user, const operand& value, const source& src)
    -> result<stdx::option<operand>> {
    const auto inst{as_inst(object)};
    if (!inst || value.is<module_ref>() || value.is<pack_ref>() || a_.is_untyped_literal(value)) {
        return stdx::option<operand>{};
    }
    const auto owner{TRY(owner_of(a_.type_of(value), src))};
    if (!owner) { return stdx::option<operand>{}; }
    auto& iface{*TRY(a_.comp_.prelude_type("Indexable", a_.u_, src))};
    // What a load read is borrowed where it is, as a method's receiver is
    const bool loaded{a_.mod().tag_of(*inst) == tag::load};
    const auto named{loaded ? a_.mod().data_of(*inst).un.operand : object};
    // What the slice borrows is worked out from the call, which is noted for its user
    const auto outer{std::exchange(a_.calling_, user)};
    const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
    // A field read through a reference is viewed where it is stored, as writable as that is
    const auto stored{!loaded && value.is<place>() ? a_.values_.find(*inst) : a_.values_.end()};
    const auto before{stored != a_.values_.end() ? stdx::option<operand>{stored->second}
                                                 : stdx::none};
    if (before) { a_.values_.insert_or_assign(*inst, value); }
    const auto put_back{gsl::finally([&] {
        if (before) { a_.values_.insert_or_assign(*inst, *before); }
    })};
    const auto view{TRY(a_.call_method(*owner, named, "view", {}, {}, src, iface))};
    a_.viewed_.insert_or_assign(user, &a_.type_of(view));
    // It is made here, so the running program keeps it in a slot of its own
    if (a_.is_comptime()) { return stdx::option<operand>{view}; }
    return stdx::option<operand>{operand{TRY(place_of(view, src))}};
}

auto indexables::hint_for(const types::type& type) const -> std::string {
    const auto kind{type.get_kind()};
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION) { return {}; }
    return fmt::format("; implement '{}' for it to index what it holds",
                       sema::builtin_display_name(*a_.u_.source, "Indexable"));
}

auto indexables::place_of(const operand& view, const source& src) -> result<place> {
    if (const auto kept{view.as_opt<place>()}) { return *kept; }
    const auto value{TRY(a_.as_runtime(view, src))};
    return a_.spill(value, *value.type, false);
}

} // namespace ghoti::sema::analysis
