#pragma once

#include <string>
#include <string_view>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/types/type.hh"

namespace ghoti::types {

[[nodiscard]] auto type_kind_display_name(type_kind kind) noexcept -> std::string_view;
// Spelled-out name of a type, honoring an INT type's width (`i32`, `u17`, ...).
[[nodiscard]] auto type_kind_display_name(const type& t) -> std::string;

// Declared names of user struct/enum/union types, which a type's `mut` and `volatile` copies share
class type_name_map {
  public:
    type_name_map() noexcept = default;
    // Names `parent` holds are found through it, and it must outlive this map
    explicit type_name_map(const type_name_map& parent) noexcept : parent_{parent} {}

    auto               insert_or_assign(const type& t, std::string_view name) -> void;
    [[nodiscard]] auto find(const type& t) const -> stdx::option<std::string_view>;

  private:
    // What a type and its qualified copies have in common
    struct identity {
        usize table;
        u64   instance;

        [[nodiscard]] auto operator==(const identity&) const noexcept -> bool = default;
    };

    struct identity_hash {
        using is_avalanching = void;
        [[nodiscard]] auto operator()(const identity& id) const noexcept -> u64;
    };

  private:
    [[nodiscard]] static auto identity_of(const type& t) -> stdx::option<identity>;

  private:
    ankerl::unordered_dense::map<identity, std::string_view, identity_hash> by_identity_;
    // A named type with no identity, keyed by itself
    ankerl::unordered_dense::map<gsl::not_null<const type*>, std::string_view> by_type_;
    stdx::option<const type_name_map&>                                         parent_;
};

} // namespace ghoti::types
