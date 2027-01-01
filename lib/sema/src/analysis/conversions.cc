#include "conversions.hh"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "bounded_bodies.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

namespace {

// Whether a value of `t` can be stored, which one of an untyped literal's type or none can't
[[nodiscard]] auto has_values(const types::type& t) -> bool {
    using types::type_kind;
    switch (t.get_kind()) {
    case type_kind::NORETURN:
    case type_kind::UNDEFINED:
    case type_kind::NULLPTR:
    case type_kind::ENUM_LITERAL:
    case type_kind::AUTO:
    case type_kind::TYPE:         return false;
    case type_kind::VOID_:        return true;
    default:                      return types::is_value_type(t.get_kind());
    }
}

} // namespace

auto conversions::made_as(const types::type& iface) -> stdx::option<made> {
    if (iface.get_kind() != types::type_kind::INTERFACE) { return stdx::none; }
    const auto n{c_.nominal_of(iface)};
    if (!n || !n->creator || !c_.is_prelude_source(*n->owner)) { return stdx::none; }
    const auto& ctor{*n->creator};
    const auto& pool{c_.constants()};
    if (ctor.bindings.size() != 1 || !ctor.bindings.front().value ||
        !pool.is_type(*ctor.bindings.front().value)) {
        return stdx::none;
    }
    static constexpr std::array<std::pair<std::string_view, kind>, 5> NAMES{{
        {"Coerces", kind::COERCES},
        {"From", kind::FROM},
        {"Into", kind::INTO},
        {"TryFrom", kind::TRY_FROM},
        {"TryInto", kind::TRY_INTO},
    }};
    const auto&                                                       m{*ctor.owner->uir};
    const auto                                                        at{std::ranges::find(
        NAMES, m.string(m.decl_at(ctor.decl).name), &std::pair<std::string_view, kind>::first)};
    if (at == NAMES.end()) { return stdx::none; }
    return made{.what = at->second, .other = &pool.type_at(*ctor.bindings.front().value)};
}

auto conversions::coerces(types::type& from, types::type& to) -> result<bool> {
    if (from.is_poison() || to.is_poison()) { return stdx::err{stop::POISON}; }
    if (!has_values(from) || !has_values(to)) { return false; }
    // Types that differ only in what may be written, here or within, are stored to be told apart
    if (&from == &to) { return true; }
    if (c_.checking_bounds()) {
        comp::bounded_bodies bodies{c_};
        // What a stand-in converts to is its bounds' to say
        if (bodies.stand_in_within(from) || bodies.stand_in_within(to)) {
            return promised(from, to);
        }
    }
    const std::pair key{gsl::not_null{&std::as_const(from)}, gsl::not_null{&std::as_const(to)}};
    if (const auto known{c_.coercions_.find(key)}; known != c_.coercions_.end()) {
        return known->second;
    }

    // Asked again on the way, as by an impl that converts, it doesn't count on itself
    c_.coercions_.insert_or_assign(key, false);
    // A file that didn't parse has nothing to ask from
    stdx::option<const unit&> parsed;
    for (const auto& u : c_.units()) {
        if (!parsed && u.uir && u.uir->instruction_count() != 0) { parsed.emplace(u); }
    }
    if (!parsed) { return stdx::err{stop::POISON}; }
    analyzer   at{c_, *parsed};
    const bool holds{at.becomes(
        operand{gir::value{gir::local_id{}, from}}, to, parsed->uir->src_of(inst_id{0}))};
    c_.coercions_.insert_or_assign(key, holds);
    return holds;
}

auto conversions::promised(const types::type& from, types::type& to) -> result<bool> {
    const auto info{comp::bounded_bodies{c_}.stand_in_of(from)};
    if (!info) { return false; }
    for (const auto bound : info->bounds) {
        const auto as{made_as(*bound)};
        if (!as || as->what != kind::COERCES || !types::is_same_unqualified(*as->other, to)) {
            continue;
        }
        // A promised view that only reads isn't one that may write
        if (TRY(coerces(*as->other, to))) { return true; }
    }
    return false;
}

auto conversions::names_type_of(const types::type& iface, const unit& u) -> bool {
    std::vector<const types::type*> pending{&iface};
    std::vector<const types::type*> seen;
    while (!pending.empty()) {
        const auto& t{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, &t)) { continue; }
        seen.emplace_back(&t);
        const auto n{c_.nominal_of(t)};
        if (n && &t != &iface && n->owner.get() == &u) { return true; }
        if (n && n->creator) {
            for (const auto& binding : n->creator->bindings) {
                if (binding.value && c_.constants().is_type(*binding.value)) {
                    pending.emplace_back(&c_.constants().type_at(*binding.value));
                }
            }
            continue;
        }
        const auto& data{t.get_data()};
        if (const auto pointee{types::pointee_of(t)}) { pending.emplace_back(pointee.raw()); }
        if (const auto s{data.as_opt<types::slice>()}) { pending.emplace_back(&s->underlying); }
        if (const auto a{data.as_opt<types::array>()}) { pending.emplace_back(&a->underlying); }
    }
    return false;
}

} // namespace ghoti::sema::analysis::comp
