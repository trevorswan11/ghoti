#pragma once

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::sema {

// Tells apart the instances of one type constructor
enum class instance_id : u64 {};

} // namespace ghoti::sema

template <> struct stdx::nullable<ghoti::sema::instance_id> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::sema::instance_id {
        return ghoti::sema::instance_id{0};
    }
    [[nodiscard]] static constexpr auto is_valid(const ghoti::sema::instance_id& id) noexcept
        -> bool {
        return id != invalid();
    }
};
