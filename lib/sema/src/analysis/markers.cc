#include "markers.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "conformance.hh"
#include "drops.hh"
#include "impls.hh"
#include "region_slots.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

using comp::marker;

[[nodiscard]] auto marker_name(marker what) -> std::string_view {
    switch (what) {
    case marker::SEND:         return "Send";
    case marker::SYNC:         return "Sync";
    case marker::OWNED:        return "Owned";
    case marker::COPY:         return "Copy";
    case marker::DROPS:        return "NeedsDrop";
    case marker::MUST_RELEASE: return "MustRelease";
    }
    return "Send";
}

// Why a type barred from a copy is, as the rest of a sentence about it
[[nodiscard]] auto
barred_because(types::copy_bar bar, const types::type& t, const sema::context& ctx) -> std::string {
    switch (bar) {
    case types::copy_bar::MARKED:
        return ctx.must_release_types.contains(&t) ? "is `@[must_release]`"
               : ctx.drop_impl_types.contains(&t)  ? "implements `Drop`"
                                                   : "is `@[move_only]`";
    case types::copy_bar::FRAME:         return "is a frame, which stays where it was made";
    case types::copy_bar::PINNED:        return "is `@[pinned]`";
    case types::copy_bar::MUTABLE_FIELD: {
        const auto& st{t.get_data().as<types::struct_t>()};
        for (usize i{0}; i < st.field_names.size(); ++i) {
            if (st.is_field_mutable(i)) {
                return fmt::format("has a `mut` field, `{}`", st.field_names[i]);
            }
        }
        break;
    }
    }
    return "has a `mut` field";
}

} // namespace

auto comp::markers::marker_of(const types::type& iface) -> stdx::option<marker> {
    if (iface.get_kind() != types::type_kind::INTERFACE) { return stdx::none; }
    const auto n{c_.nominal_of(iface)};
    if (!n || !c_.is_prelude_source(*n->owner) || !n->declaring_decl) { return stdx::none; }
    const auto& m{*n->owner->uir};
    const auto  name{m.string(m.decl_at(*n->declaring_decl).name)};
    for (const auto what : {marker::SEND,
                            marker::SYNC,
                            marker::OWNED,
                            marker::COPY,
                            marker::DROPS,
                            marker::MUST_RELEASE}) {
        if (name == marker_name(what)) { return what; }
    }
    return stdx::none;
}

auto comp::markers::is_copy(const types::type& iface) -> bool {
    return marker_of(iface) == stdx::option<marker>{marker::COPY};
}

auto comp::markers::is_answered(const types::type& iface) -> bool {
    const auto what{marker_of(iface)};
    return what == stdx::option<marker>{marker::COPY} ||
           what == stdx::option<marker>{marker::DROPS} ||
           what == stdx::option<marker>{marker::MUST_RELEASE};
}

auto comp::markers::holds(types::type& target, types::type& iface) -> result<bool> {
    return !TRY(obstacle(target, iface));
}

auto comp::markers::obstacle(types::type& target, types::type& iface)
    -> result<stdx::option<std::string>> {
    const auto what{marker_of(iface)};
    const auto n{c_.nominal_of(iface)};
    if (!what || !n) { return stdx::option<std::string>{}; }
    inquiry q{.prelude = n->owner, .at = n->owner->uir->src_of(n->inst)};
    return why_not(target, *what, q);
}

auto comp::markers::explained(types::type& target, types::type& iface)
    -> result<stdx::option<std::string>> {
    const auto what{marker_of(iface)};
    const auto found{TRY(obstacle(target, iface))};
    if (!what || !found) { return stdx::option<std::string>{}; }
    // The type's own negative impl is the whole answer, which a note at it already gives
    if (*found == fmt::format("never implements `{}`", marker_name(*what))) {
        return stdx::option<std::string>{};
    }
    // A part reads as its own subject, and anything else is said of the type
    const bool names_part{found->starts_with("its ") || found->starts_with("each ")};
    return stdx::option<std::string>{names_part ? *found : fmt::format("it {}", *found)};
}

auto comp::markers::interface_of(marker what, const inquiry& q)
    -> result<gsl::not_null<types::type*>> {
    return c_.prelude_type(marker_name(what), *q.prelude, q.at);
}

auto comp::markers::why_not(types::type& target, marker what, inquiry& q)
    -> result<stdx::option<std::string>> {
    // A type that holds itself, as a list's node does, is whatever its other parts make it
    const asked here{.type = &target, .what = what};
    if (std::ranges::contains(q.open, here)) { return stdx::option<std::string>{}; }
    q.open.emplace_back(here);
    const auto closes{gsl::finally([&] { q.open.pop_back(); })};

    // No impl says whether a type is copied, so only what it is answers
    if (what == marker::COPY) { return copy_obstacle(target, q); }
    if (what == marker::DROPS || what == marker::MUST_RELEASE) {
        return drop_obstacle(target, what, q);
    }

    auto&      iface{*TRY(interface_of(what, q))};
    const auto kind{target.get_kind()};
    // A reference's impls are its pointee's, which says nothing of the borrow itself
    const bool borrows{kind == types::type_kind::REFERENCE || kind == types::type_kind::SLICE};
    if (!borrows) {
        if (TRY(comp::impls{c_}.denial_for(target, iface))) {
            return stdx::option<std::string>{
                fmt::format("never implements `{}`", marker_name(what))};
        }
        if (TRY(comp::impls{c_}.impl_for(target, iface))) { return stdx::option<std::string>{}; }
        // An impl written for the type says when it holds, which takes the place of its parts
        if (TRY(comp::impls{c_}.written_for(target, iface))) {
            return stdx::option<std::string>{fmt::format(
                "doesn't meet the `where` clause of its impl of `{}`", marker_name(what))};
        }
    }
    return shape_obstacle(target, what, q);
}

auto comp::markers::resolve_held(types::type& target) -> result<void> {
    std::vector<gsl::not_null<types::type*>> pending{&target};
    std::vector<gsl::not_null<types::type*>> seen;
    while (!pending.empty()) {
        auto& next{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, gsl::not_null{&next})) { continue; }
        seen.emplace_back(&next);

        const auto& data{next.get_data()};
        if (const auto arr{data.as_opt<types::array>()}) {
            pending.emplace_back(&arr->underlying);
            continue;
        }
        if (const auto fn{data.as_opt<types::closure_t>()}) {
            for (const auto& capture : fn->captures) {
                pending.emplace_back(capture.captured_type);
            }
            continue;
        }
        // An enum is marked `@[move_only]` when it resolves, as a struct or a union is
        if (const auto n{c_.nominal_of(next)}) {
            TRY(c_.require_fields(*n->owner, n->owner->uir->src_of(n->inst), next));
        }
        const auto st{data.as_opt<types::struct_t>()};
        const auto un{data.as_opt<types::union_t>()};
        if (!st && !un) { continue; }
        for (const auto field : st ? st->fields : un->fields) {
            if (field) { pending.emplace_back(field.raw()); }
        }
    }
    return {};
}

auto comp::markers::drop_obstacle(types::type& target, marker what, inquiry& q)
    -> result<stdx::option<std::string>> {
    if (target.get_kind() == types::type_kind::STAND_IN) {
        if (TRY(comp::conformance{c_}.implements(target, *TRY(interface_of(what, q))))) {
            return stdx::option<std::string>{};
        }
        return stdx::option<std::string>{fmt::format("isn't bounded by `{}`", marker_name(what))};
    }
    if (what == marker::MUST_RELEASE) {
        if (TRY(comp::drops{c_}.must_release(target))) { return stdx::option<std::string>{}; }
        return stdx::option<std::string>{std::string{"may be let go of"}};
    }
    if (TRY(comp::drops{c_}.needed(target))) { return stdx::option<std::string>{}; }
    return stdx::option<std::string>{std::string{"has nothing to drop"}};
}

auto comp::markers::copy_obstacle(types::type& target, inquiry& q)
    -> result<stdx::option<std::string>> {
    // A type parameter has only what its bounds give it
    if (target.get_kind() == types::type_kind::STAND_IN) {
        if (TRY(comp::conformance{c_}.implements(target, *TRY(interface_of(marker::COPY, q))))) {
            return stdx::option<std::string>{};
        }
        return stdx::option<std::string>{std::string{"isn't bounded by `Copy`"}};
    }

    TRY(resolve_held(target));
    const auto& marked{c_.ctx().move_only_types};
    if (!types::is_move_only(marked, target)) { return stdx::option<std::string>{}; }
    const auto root{types::move_only_root(marked, target)};
    const auto bar{root ? types::copy_bar_of(marked, *root) : stdx::none};
    if (!root || !bar) { return stdx::option<std::string>{std::string{"is move-only"}}; }
    // A type parameter it holds is copied only when a bound says so
    const auto why{root->get_kind() == types::type_kind::STAND_IN
                       ? std::string{"isn't bounded by `Copy`"}
                       : barred_because(*bar, *root, c_.ctx())};
    const auto path{types::move_only_path(marked, target)};
    if (path.empty()) { return stdx::option<std::string>{why}; }
    return stdx::option<std::string>{fmt::format(
        "holds a '{}' in `{}`, which {}", c_.ctx().type_display_name(*root), path, why)};
}

auto comp::markers::part_obstacle(std::string_view part, types::type& type, marker what, inquiry& q)
    -> result<stdx::option<std::string>> {
    const auto inner{TRY(why_not(type, what, q))};
    if (!inner) { return stdx::option<std::string>{}; }
    return stdx::option<std::string>{
        fmt::format("{} is a '{}', which {}", part, c_.ctx().type_display_name(type), *inner)};
}

auto comp::markers::borrow_obstacle(types::type& pointee, bool is_mut, marker what, inquiry& q)
    -> result<stdx::option<std::string>> {
    if (what == marker::OWNED) {
        return stdx::option<std::string>{std::string{"borrows what it refers to"}};
    }
    // A shared borrow is as good as sharing the value, and an exclusive one as good as moving it
    const auto needed{what == marker::SEND && is_mut ? marker::SEND : marker::SYNC};
    const auto inner{TRY(why_not(pointee, needed, q))};
    if (!inner) { return stdx::option<std::string>{}; }
    return stdx::option<std::string>{
        fmt::format("refers to a '{}', which {}", c_.ctx().type_display_name(pointee), *inner)};
}

auto comp::markers::owned_obstacle(std::string_view                   part,
                                   types::type&                       type,
                                   gsl::span<const comp::region_term> terms,
                                   inquiry& q) -> result<stdx::option<std::string>> {
    const bool owns{
        std::ranges::contains(terms, comp::region_term::kind::SELF, &comp::region_term::what)};
    if (!owns) { return part_obstacle(part, type, marker::OWNED, q); }
    const auto& data{type.get_data()};
    if (const auto array{data.as_opt<types::array>()}) {
        return owned_obstacle(part, array->underlying, terms, q);
    }
    if (const auto st{data.as_opt<types::struct_t>()}; st && st->is_anonymous) {
        for (const auto field : st->fields) {
            if (!field) { continue; }
            const auto count{comp::region_slots{c_}.slots_of(*field).size()};
            if (auto found{TRY(owned_obstacle(part, *field, terms.first(count), q))}) {
                return found;
            }
            terms = terms.subspan(count);
        }
        return stdx::option<std::string>{};
    }

    const auto borrow{data.as_opt<types::reference>()};
    const auto view{data.as_opt<types::slice>()};
    if ((!borrow && !view) || terms.front().what != comp::region_term::kind::SELF) {
        return part_obstacle(part, type, marker::OWNED, q);
    }
    return owned_obstacle(
        part, borrow ? borrow->underlying : view->underlying, terms.subspan(1), q);
}

auto comp::markers::shape_obstacle(types::type& target, marker what, inquiry& q)
    -> result<stdx::option<std::string>> {
    using types::type_kind;
    auto        nothing{stdx::option<std::string>{}};
    const bool  is_mut{target.get_key().get_mut() == types::mut::MUTABLE};
    const auto& data{target.get_data()};
    switch (target.get_kind()) {
    case type_kind::REFERENCE:
        return borrow_obstacle(data.as<types::reference>().underlying, is_mut, what, q);
    case type_kind::SLICE:
        return borrow_obstacle(data.as<types::slice>().underlying, is_mut, what, q);
    // A raw pointer owns up to nothing, and `builtin` says it never crosses a thread
    case type_kind::POINTER:
        if (what == marker::OWNED) { return nothing; }
        return stdx::option<std::string>{std::string{"is a raw pointer"}};
    case type_kind::ARRAY:
        return part_obstacle("each element", data.as<types::array>().underlying, what, q);
    case type_kind::VECTOR:
        return part_obstacle("each lane", data.as<types::vector>().underlying, what, q);
    case type_kind::STRUCT:
    case type_kind::UNION:  {
        const auto n{c_.nominal_of(target)};
        if (n) { TRY(c_.require_fields(*n->owner, n->owner->uir->src_of(n->inst), target)); }
        const auto st{data.as_opt<types::struct_t>()};
        const auto un{data.as_opt<types::union_t>()};
        const auto fields{st ? st->fields : un->fields};
        const auto names{st ? st->field_names : un->field_names};
        for (usize i{0}; i < fields.size(); ++i) {
            if (!fields[i]) { continue; }
            const auto part{i < names.size() ? fmt::format("its field `{}`", names[i])
                                             : fmt::format("its element {}", i)};
            // A `mut` field is written through `&self`, which two threads could do at once
            if (what == marker::SYNC && st && st->is_field_mutable(i)) {
                return stdx::option<std::string>{
                    fmt::format("{} is `mut`, written through a shared reference", part)};
            }
            const auto terms{what == marker::OWNED && n ? comp::region_slots{c_}.field_terms(*n, i)
                                                        : std::vector<comp::region_term>{}};
            if (auto found{terms.empty() ? TRY(part_obstacle(part, *fields[i], what, q))
                                         : TRY(owned_obstacle(part, *fields[i], terms, q))}) {
                return found;
            }
        }
        return nothing;
    }
    case type_kind::CLOSURE: {
        for (const auto& capture : data.as<types::closure_t>().captures) {
            const auto part{fmt::format("its capture `{}`", capture.name)};
            const bool by_ref{capture.mode == types::capture_mode::REF ||
                              capture.mode == types::capture_mode::MUT_REF};
            if (!by_ref) {
                if (auto found{TRY(part_obstacle(part, *capture.captured_type, what, q))}) {
                    return found;
                }
                continue;
            }
            const auto inner{TRY(borrow_obstacle(
                *capture.captured_type, capture.mode == types::capture_mode::MUT_REF, what, q))};
            if (inner) {
                return stdx::option<std::string>{
                    fmt::format("{} is taken by reference, which {}", part, *inner)};
            }
        }
        return nothing;
    }
    case type_kind::FUNCTION:
        if (!data.as<types::function>().erased) { return nothing; }
        return stdx::option<std::string>{
            std::string{"is a `dyn Fn`, which may hold anything behind it"}};
    case type_kind::DYN: {
        // Every implementer has what the interface requires, so the object does too
        auto&                                    iface{data.as<types::dyn_t>().interface};
        auto&                                    wanted{*TRY(interface_of(what, q))};
        std::vector<gsl::not_null<types::type*>> pending{&iface};
        std::vector<gsl::not_null<types::type*>> seen;
        while (!pending.empty()) {
            const auto next{pending.back()};
            pending.pop_back();
            if (std::ranges::contains(seen, next)) { continue; }
            seen.emplace_back(next);
            if (next.get() == &wanted) { return nothing; }
            if (const auto n{c_.nominal_of(*next)}) {
                for (const auto& more : comp::conformance{c_}.interface_requirements(*n)) {
                    pending.emplace_back(&types::bound_interface(*more.type));
                }
            }
        }
        return stdx::option<std::string>{
            fmt::format("may hold any implementer of `{}`, which doesn't require `{}`",
                        c_.ctx().type_display_name(iface),
                        marker_name(what))};
    }
    case type_kind::FRAME: {
        // A frame holds the locals that live across its suspends, known once its body is split
        const auto& frame{data.as<types::frame_t>()};
        if (!frame.storage->layout && frame.storage->on_demand) { frame.storage->on_demand(); }
        if (!frame.storage->layout) {
            return stdx::option<std::string>{std::string{"has a frame that isn't laid out yet"}};
        }
        for (const auto kept : frame.storage->kept) {
            if (auto why{TRY(why_not(*kept, what, q))}) { return why; }
        }
        return why_not(*frame.storage->layout, what, q);
    }
    case type_kind::STAND_IN: {
        // A type parameter has only what its bounds give it
        if (TRY(comp::conformance{c_}.implements(target, *TRY(interface_of(what, q))))) {
            return nothing;
        }
        return stdx::option<std::string>{fmt::format("isn't bounded by `{}`", marker_name(what))};
    }
    case type_kind::OPAQUE:
        return stdx::option<std::string>{
            std::string{"is opaque, so nothing is known of what it holds"}};
    default: return nothing;
    }
}

} // namespace ghoti::sema::analysis
