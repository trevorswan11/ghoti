#pragma once

#include <string>
#include <string_view>

#include <gsl/span>
#include <stdx/types.hh>

#include "gir/semantics.hh"
#include "support/big_int.hh"

// What runtime safety checks and what each failed check panics with. An instruction that
// `is_checked` leaves its checks to whatever runs it, and sema branches on the others itself.
namespace ghoti::gir::checks {

// When a checked instruction panics
enum class condition : u8 {
    OVERFLOWS,        // the exact result doesn't fit the type
    OPERAND_IS_MIN,   // the operand is the type's least value, which has no negation
    DIVISOR_IS_ZERO,  // `x / 0`
    MIN_BY_MINUS_ONE, // the type's least value is divided by -1
    LEAVES_REMAINDER, // the quotient of an exact division isn't an integer
    AMOUNT_TOO_WIDE,  // the shift amount, read as unsigned, isn't below the width
    OUT_OF_BOUNDS,    // the float isn't strictly between its `float_bounds`, as a NaN never is
};

struct check {
    condition        fails_when;
    std::string_view message;
};

// The checks a checked integer operation makes, in order, empty for one that can't fail
[[nodiscard]] auto checks_of(semantics::int_op op, bool is_signed) noexcept
    -> gsl::span<const check>;
[[nodiscard]] auto checks_of(semantics::int_unary_op op, bool is_signed) noexcept
    -> gsl::span<const check>;

// A checked float to integer cast
inline constexpr check FLOAT_TO_INT{condition::OUT_OF_BOUNDS,
                                    "float value out of range for integer cast"};

// The integers just past each end of a type. A float truncates into it iff strictly between them,
// once `below` is rounded down into the float's format and `above` to nearest.
struct float_bounds {
    big_int below;
    big_int above;
};

[[nodiscard]] auto float_bounds_of(semantics::int_domain to) -> float_bounds;

// The panics sema emits after a branch of its own, each named for what was wrong
inline constexpr std::string_view INDEX_OUT_OF_BOUNDS{"index out of bounds"};
inline constexpr std::string_view SLICE_OUT_OF_BOUNDS{"slice range out of bounds"};
inline constexpr std::string_view INT_OUT_OF_RANGE{"integer value out of range for target type"};
inline constexpr std::string_view INVALID_ENUM_VALUE{"invalid enum value"};
inline constexpr std::string_view INCORRECT_ALIGNMENT{"incorrect alignment"};
inline constexpr std::string_view NULL_REFERENCE{"null reference"};
inline constexpr std::string_view NULL_DEREFERENCE{"dereference of null pointer"};
inline constexpr std::string_view EMPTY_OPTIONAL{"'!' unwrapped an empty optional"};
inline constexpr std::string_view ERRORED_RESULT{"'!' unwrapped an errored result"};
inline constexpr std::string_view MEMCPY_LENGTHS{"@memcpy with mismatched slice lengths"};
inline constexpr std::string_view MEMMOVE_LENGTHS{"@memmove with mismatched slice lengths"};
inline constexpr std::string_view REACHED_UNREACHABLE{"reached unreachable code"};
inline constexpr std::string_view PANIC{"panic"};
inline constexpr std::string_view ASSERTION_FAILED{"assertion failed"};
inline constexpr std::string_view VERIFICATION_FAILED{"verification failed"};

// A value stored in a field whose `@[excludes]` rules it out
[[nodiscard]] auto excluded_value(std::string_view field) -> std::string;
// A read of a union field that isn't the active one
[[nodiscard]] auto inactive_field(std::string_view field) -> std::string;

} // namespace ghoti::gir::checks
