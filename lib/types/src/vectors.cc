#include "types/vectors.hh"

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/callables.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::types {

auto vector_of(const type& t) noexcept -> stdx::option<const types::vector&> {
    return t.get_data().as_opt<types::vector>();
}

auto is_vector(const type& t) noexcept -> bool { return t.get_kind() == type_kind::VECTOR; }

auto vector_bits(const types::vector& vec, u32 ptr_bits) noexcept -> u64 {
    const auto& lane{vec.underlying};
    u64         lane_bits{0};
    switch (lane.get_kind()) {
    case type_kind::INT:      lane_bits = int_width(lane); break;
    case type_kind::BOOL:     lane_bits = 1; break;
    case type_kind::ISIZE:
    case type_kind::USIZE:
    case type_kind::POINTER:  lane_bits = ptr_bits; break;
    case type_kind::STAND_IN: lane_bits = 8; break;
    default:                  lane_bits = float_bits(lane.get_kind()); break;
    }
    // Only a body nothing emits has an unknown length, measured as one lane
    return lane_bits * vec.len.known().value_or(1);
}

auto vector_lane_rejection(const type& lane) -> stdx::option<std::string> {
    switch (lane.get_kind()) {
    case type_kind::INT: {
        const auto bits{int_width(lane)};
        if (bits == 0) { return "a lane needs at least one bit"; }
        if (bits > 128) { return "integer lanes are at most 128 bits wide"; }
        return stdx::none;
    }
    case type_kind::ISIZE:
    case type_kind::USIZE:
    case type_kind::BOOL:
    case type_kind::F16:
    case type_kind::F32:
    case type_kind::F64:
    case type_kind::F128:    return stdx::none;
    case type_kind::F80:     return "no hardware has 'f80' vectors";
    case type_kind::POINTER: {
        const auto referent{pointee_of(lane)};
        if (is_fat_callable(lane) || (referent && referent->get_kind() == type_kind::DYN)) {
            return "a fat pointer is two words, not one lane";
        }
        return stdx::none;
    }
    default: return "lanes are integers, floats, 'bool', or pointers";
    }
}

} // namespace ghoti::types
