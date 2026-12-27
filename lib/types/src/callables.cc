#include "types/callables.hh"

#include <gsl/pointers>
#include <stdx/option.hh>

#include "types/type.hh"

namespace ghoti::types {

auto signature_of(const type& fn_value_type) noexcept -> stdx::option<const types::function&> {
    gsl::not_null<const type*> target{&fn_value_type};
    if (const auto ref{target->get_data().as_opt<types::reference>()}) {
        target = &ref->underlying;
    }
    if (const auto ptr{target->get_data().as_opt<types::pointer>()}) { target = &ptr->underlying; }
    return target->get_data().as_opt<types::function>();
}

auto is_erased_fn(const type& t) noexcept -> bool {
    const auto fn{t.get_data().as_opt<types::function>()};
    return fn && fn->erased;
}

auto fat_callable_fn(const type& t) noexcept -> stdx::option<const types::function&> {
    gsl::not_null<const type*> target{&t};
    if (const auto p{t.get_data().as_opt<types::pointer>()}) {
        if (p->to_fn_slot) { return stdx::none; }
        target = &p->underlying;
    }
    const auto fn{target->get_data().as_opt<types::function>()};
    if (!fn || !fn->erased) { return stdx::none; }
    return *fn;
}

auto is_fat_callable(const type& t) noexcept -> bool { return fat_callable_fn(t).has_value(); }

auto is_nullable_fn(const type& t) noexcept -> bool {
    const auto p{t.get_data().as_opt<types::pointer>()};
    return p && !p->to_fn_slot && p->underlying.get_kind() == type_kind::FUNCTION;
}

auto is_fn_slot_pointer(const type& t) noexcept -> bool {
    const auto p{t.get_data().as_opt<types::pointer>()};
    return p && p->to_fn_slot;
}

} // namespace ghoti::types
