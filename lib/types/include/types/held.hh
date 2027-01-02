#pragma once

#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>

#include "types/type.hh"

namespace ghoti::types {

using type_set = ankerl::unordered_dense::set<gsl::not_null<const type*>>;

// Calls `each` with every type `t` holds directly and by value, a closure's captures aside
template <typename Each> auto each_part(const type& t, const Each& each) -> void {
    const auto& data{t.get_data()};
    const auto  all{[&](const auto& fields) {
        for (const auto field : fields) {
            if (field) { each(*field); }
        }
    }};
    if (const auto st{data.as_opt<types::struct_t>()}) { return all(st->fields); }
    if (const auto un{data.as_opt<types::union_t>()}) { return all(un->fields); }
    if (const auto arr{data.as_opt<types::array>()}) { each(arr->underlying); }
}

// The same with what a closure's environment stores, which is all that its size depends on
template <typename Each> auto each_stored(const type& t, const Each& each) -> void {
    const auto closure{t.get_data().as_opt<types::closure_t>()};
    if (!closure) { return each_part(t, each); }
    for (const auto& capture : closure->captures) { each(*capture.storage_type); }
}

// Whether `found` holds for `t` or a type anywhere in it, asking about each type once
template <typename Found, typename Parts>
[[nodiscard]] auto any_held(const type& t, const Found& found, const Parts& parts) -> bool {
    if (found(t)) { return true; }
    std::vector<gsl::not_null<const type*>> pending;
    const auto add{[&](const type& part) { pending.emplace_back(&part); }};
    parts(t, add);
    if (pending.empty()) { return false; }

    type_set seen{gsl::not_null{&t}};
    while (!pending.empty()) {
        const auto next{pending.back()};
        pending.pop_back();
        if (!seen.insert(next).second) { continue; }
        if (found(*next)) { return true; }
        parts(*next, add);
    }
    return false;
}
template <typename Found> [[nodiscard]] auto any_held(const type& t, const Found& found) -> bool {
    return any_held(t, found, [](const type& at, const auto& each) { each_part(at, each); });
}

} // namespace ghoti::types
