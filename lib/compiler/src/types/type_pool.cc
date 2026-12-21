#include "compiler/types/type_pool.hh"

#include <algorithm>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"

namespace ghoti::types {

type_pool::type_pool(ghoti::arena& arena)
    : arena_{arena}, intern_{stdx::make_box<ip::pool>(arena)} {}

type_pool::type_pool(ghoti::arena& arena, const type_pool& parent)
    : arena_{arena}, intern_{stdx::make_box<ip::pool>(arena, parent.intern())} {}

type_pool::~type_pool() = default;

auto type_pool::get_or_emplace(const types::key_t& key) -> gsl::not_null<type*> {
    // An array's elements are as mutable as the path to it, so its type never says `mut`
    if (key.get_kind() == type_kind::ARRAY &&
        (key.get_mut() & types::mut::CONSTANT) != types::mut::CONSTANT) {
        auto constant{key};
        constant.set_mut(key.get_mut() | types::mut::CONSTANT);
        return intern_->type_for(constant);
    }
    return intern_->type_for(key);
}

auto type_pool::get_many_unsafe(usize count) noexcept -> type_span {
    return make_uninit_span<gsl::not_null<type*>>(arena_, count);
}

auto type_pool::get_many_pending(usize count) noexcept -> gsl::span<stdx::option<type&>> {
    return arena_.make_span<stdx::option<type&>>(count);
}

auto type_pool::settle(gsl::span<const stdx::option<type&>> slots) noexcept -> type_span {
    auto types{get_many_unsafe(slots.size())};
    std::ranges::transform(slots, types.begin(), [](stdx::option<type&> slot) {
        return gsl::not_null<type*>{slot.get()};
    });
    return types;
}

auto type_pool::get_many(usize count, type& common_type) noexcept -> type_span {
    auto types{get_many_unsafe(count)};
    for (usize i{0}; i < count; ++i) { types[i] = &common_type; }
    return types;
}

auto type_pool::strip_modifiers(const type& old_type, types::mutability_modifiers mut)
    -> gsl::not_null<type*> {
    auto key{old_type.get_key()};
    key.set_mut(key.get_mut() & ~mut);

    // Resolve here since the type information doesn't contain modifier information
    auto new_type{(*this)[key]};
    new_type->resolve_if<type::data_t>(old_type.get_data());
    new_type->copy_identity_from(old_type);
    return new_type;
}

} // namespace ghoti::types
