#pragma once

#include <concepts>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "support/arena.hh"
#include "types/type.hh"

namespace ghoti::ip { class pool; } // namespace ghoti::ip

namespace ghoti::types {

// All associated type lifetimes are tied to the pool, which interns them as `ip` entries
//
// Can be constructed as a layer over `parent`, whose intern pool must be frozen and outlive it. A
// type the parent holds is found there, and anything new is allocated in `arena`
class type_pool {
  public:
    explicit type_pool(ghoti::arena& arena);
    type_pool(ghoti::arena& arena, const type_pool& parent);
    ~type_pool();

    MAKE_MOVE_CONSTRUCTABLE_ONLY(type_pool)

    [[nodiscard]] auto arena() noexcept -> auto& { return arena_; }
    // The intern pool every type is created in, which also holds the interned values
    [[nodiscard]] auto intern(this auto&& self) noexcept -> auto& { return *self.intern_; }

    // Gets a type by its key or emplace's it into the internal cache
    [[nodiscard]] auto operator[](const types::key_t& key) -> gsl::not_null<type*> {
        return get_or_emplace(key);
    }

    // Allocate a quasi-contiguous span of types with the provided keys
    template <std::same_as<types::key_t>... Keys>
    [[nodiscard]] auto get_many(Keys&&... keys) noexcept -> type_span {
        auto  types{make_uninit_span<gsl::not_null<type*>>(arena_, sizeof...(Keys))};
        usize i{0};
        (..., (types[i++] = get_or_emplace(keys)));
        return types;
    }

    // Allocates the requested number of types but does not initialize any data, so each must be
    // filled before it is read
    [[nodiscard]] auto get_many_unsafe(usize count) noexcept -> type_span;
    // Allocates slots for types that are filled in as they resolve, each empty until then
    [[nodiscard]] auto get_many_pending(usize count) noexcept -> gsl::span<stdx::option<type&>>;
    // The types of slots that have all resolved
    [[nodiscard]] auto settle(gsl::span<const stdx::option<type&>> slots) noexcept -> type_span;

    // Allocate a quasi-contiguous span of types with the same types
    [[nodiscard]] auto get_many(usize count, type& common_type) noexcept -> type_span;

    // Allocate a quasi-contiguous span of types with the same key types
    [[nodiscard]] auto get_many(usize count, types::key_t common_key) noexcept -> type_span {
        return get_many(count, *get_or_emplace(common_key));
    }

    // The type of a value read from a place of type `t`: a value is never `mut` or `volatile`
    template <typename Type> [[nodiscard]] auto value_type(Type& t) -> gsl::not_null<Type*> {
        if (!is_value_type(t.get_kind()) || qualifies_elements(t.get_kind())) { return &t; }
        return with_const(*strip_volatile(t), true);
    }

    template <typename Type> [[nodiscard]] auto strip_const(Type& t) -> gsl::not_null<Type*> {
        if (!t.is_constant()) { return &t; }
        return strip_modifiers(t, types::mut::CONSTANT);
    }

    template <typename Type> [[nodiscard]] auto strip_volatile(Type& t) -> gsl::not_null<Type*> {
        if (!t.is_volatile()) { return &t; }
        return strip_modifiers(t, types::mut::VOLATILE);
    }

    template <typename Type>
    [[nodiscard]] auto with_const(Type& t, bool is_const) -> gsl::not_null<Type*> {
        if (t.is_constant() == is_const) { return &t; }
        if (!is_const) { return strip_modifiers(t, types::mut::CONSTANT); }

        auto key{t.get_key()};
        key.set_mut(key.get_mut() | types::mut::CONSTANT);
        const auto new_type{(*this)[key]};
        new_type->template resolve_if<type::data_t>(t.get_data());
        new_type->copy_identity_from(t);
        return new_type;
    }

    template <typename Type>
    [[nodiscard]] auto with_volatile(Type& t, bool is_vol) -> gsl::not_null<Type*> {
        if (t.is_volatile() == is_vol) { return &t; }
        if (!is_vol) { return strip_modifiers(t, types::mut::VOLATILE); }

        auto key{t.get_key()};
        key.set_mut(key.get_mut() | types::mut::VOLATILE);
        const auto new_type{(*this)[key]};
        new_type->template resolve_if<type::data_t>(t.get_data());
        new_type->copy_identity_from(t);
        return new_type;
    }

  private:
    [[nodiscard]] auto get_or_emplace(const types::key_t& key) -> gsl::not_null<type*>;
    [[nodiscard]] auto strip_modifiers(const type& old_type, types::mutability_modifiers mut)
        -> gsl::not_null<type*>;

  private:
    ghoti::arena&       arena_;
    stdx::box<ip::pool> intern_;
};

} // namespace ghoti::types
