#pragma once

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::types {

// Tells apart the instances of one type constructor
enum class instance_id : u64 {};

} // namespace ghoti::types

template <> struct stdx::nullable<ghoti::types::instance_id> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::types::instance_id {
        return ghoti::types::instance_id{0};
    }
    [[nodiscard]] static constexpr auto is_valid(const ghoti::types::instance_id& id) noexcept
        -> bool {
        return id != invalid();
    }
};
