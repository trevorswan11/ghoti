#include <compare>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "support/float128.hh"
#include "support/float80.hh"
#include "support/int128.hh"

namespace ghoti::tests {

namespace {

enum class Op : u8 {
    ADD,
    SUB,
    MUL,
    DIV,
    REM,
    COMPARE,
    SQRT,
    FLOOR,
    CEIL,
    TRUNC,
    TO_SINGLE,
    TO_DOUBLE,
    TO_I64,
    FROM_SINGLE,
    FROM_DOUBLE,
    FROM_I64,
};

struct x87_vector {
    Op  op;
    u16 lhs_high;
    u64 lhs_low;
    u16 rhs_high;
    u64 rhs_low;
    u16 expected_high;
    u64 expected_low;
};

// What an x87 gave; see tools/gen_x87_vectors.c
const std::vector<x87_vector> ORACLE{
#include "data/x87_vectors.inc"
};

[[nodiscard]] auto bits_of(u16 high, u64 low) -> u128 { return (u128{high} << 64) | u128{low}; }

[[nodiscard]] auto x87(u16 high, u64 low) -> f80 { return f80::from_bits(bits_of(high, low)); }

[[nodiscard]] auto order_of(f80 lhs, f80 rhs) -> u64 {
    const auto order{lhs <=> rhs};
    if (order == std::partial_ordering::less) { return 0; }
    if (order == std::partial_ordering::equivalent) { return 1; }
    return order == std::partial_ordering::greater ? 2 : 3;
}

// The integer `fistp` stores, its invalid flag above it
[[nodiscard]] auto stored_int(f80 value) -> u128 {
    constexpr u64 INDEFINITE{u64{1} << 63};
    const auto    held{value.to_int()};
    const i128    min{-(i128{1} << 63)};
    if (!held || *held < min || -min <= *held) { return bits_of(1, INDEFINITE); }
    return u128{static_cast<u64>(static_cast<u128>(*held))};
}

[[nodiscard]] auto run(const x87_vector& vector) -> u128 {
    const auto lhs{x87(vector.lhs_high, vector.lhs_low)};
    const auto rhs{x87(vector.rhs_high, vector.rhs_low)};
    const u128 source{vector.lhs_low};
    switch (vector.op) {
    case Op::ADD:         return (lhs + rhs).bits();
    case Op::SUB:         return (lhs - rhs).bits();
    case Op::MUL:         return (lhs * rhs).bits();
    case Op::DIV:         return (lhs / rhs).bits();
    case Op::REM:         return remainder_trunc(lhs, rhs).bits();
    case Op::COMPARE:     return u128{order_of(lhs, rhs)};
    case Op::SQRT:        return lhs.sqrt().bits();
    case Op::FLOOR:       return lhs.floor().bits();
    case Op::CEIL:        return lhs.ceil().bits();
    case Op::TRUNC:       return lhs.trunc().bits();
    case Op::TO_SINGLE:   return lhs.to_float(float_format::SINGLE);
    case Op::TO_DOUBLE:   return lhs.to_float(float_format::DOUBLE);
    case Op::TO_I64:      return stored_int(lhs);
    case Op::FROM_SINGLE: return f80::from_float(source, float_format::SINGLE).bits();
    case Op::FROM_DOUBLE: return f80::from_float(source, float_format::DOUBLE).bits();
    case Op::FROM_I64:    return f80::from_int(static_cast<i64>(vector.lhs_low)).bits();
    }
    return {};
}

} // namespace

TEST_CASE("f80 gives what an x87 does, bit for bit") {
    REQUIRE(ORACLE.size() > 10'000);
    usize                    mismatches{0};
    std::vector<std::string> first_mismatches;
    for (const auto& vector : ORACLE) {
        const auto expected{bits_of(vector.expected_high, vector.expected_low)};
        const auto result{run(vector)};
        if (result == expected) { continue; }
        ++mismatches;
        if (first_mismatches.size() < 20) {
            first_mismatches.emplace_back(
                fmt::format("op {}: {:04x}:{:016x}, {:04x}:{:016x} gave {:04x}:{:016x}, not "
                            "{:04x}:{:016x}",
                            static_cast<u32>(vector.op),
                            vector.lhs_high,
                            vector.lhs_low,
                            vector.rhs_high,
                            vector.rhs_low,
                            result.high,
                            result.low,
                            vector.expected_high,
                            vector.expected_low));
        }
    }
    CAPTURE(first_mismatches);
    CHECK(mismatches == 0);
}

TEST_CASE("f80 tells its encodings apart") {
    const auto pseudo_denormal{x87(0, 0x8000000000000000)};
    CHECK(pseudo_denormal.is_finite());
    CHECK(pseudo_denormal == x87(1, 0x8000000000000000));
    CHECK(pseudo_denormal.bits() != x87(1, 0x8000000000000000).bits());

    const auto invalid{
        GENERATE(x87(0x3fff, 0x4000000000000000), x87(0x7fff, 0), x87(0xffff, 0x4000000000000001))};
    CHECK(invalid.is_invalid());
    CHECK_FALSE(invalid.is_nan());
    CHECK_FALSE(invalid.is_infinite());
    CHECK_FALSE(invalid.is_finite());
    CHECK((invalid + f80::zero()).bits() == f80::indefinite().bits());

    CHECK(x87(0x7fff, 0x8000000000000001).is_signaling());
    CHECK_FALSE(f80::indefinite().is_signaling());
    CHECK(f80::infinity(true).is_infinite());
}

TEST_CASE("f80 negates and drops the sign of any encoding") {
    const auto value{GENERATE(x87(0x3fff, 0x4000000000000000), // unnormal
                              x87(0x7fff, 0x8000000000000001), // signaling NaN
                              x87(0, 0))};
    CHECK((-value).bits() == (value.bits() | (u128{0x8000} << 64)));
    CHECK((-value).abs().bits() == value.bits());
}

TEST_CASE("f80 converts to and from the formats and widths an x87 has no instruction for") {
    const auto third{f80::from_int(1) / f80::from_int(3)};
    CHECK(third.to_float(float_format::HALF) == u128{0x3555});
    CHECK(f80::from_float(u128{0x3555}, float_format::HALF).to_float(float_format::HALF) ==
          u128{0x3555});
    // Every f80 is an f128 exactly
    CHECK(f80::from_float(third.to_float(float_format::QUAD), float_format::QUAD).bits() ==
          third.bits());
    // Halfway between two values, which goes to the even one
    const auto halfway{f128::from_uint((u128{1} << 64) + 1)};
    CHECK(f80::from_f128(halfway).to_uint() == u128{1} << 64);

    CHECK(f80::from_uint(~u128{0}).bits() == x87(0x407f, 0x8000000000000000).bits());
    CHECK_FALSE(f80::from_uint(~u128{0}).to_uint());
    CHECK(f80::from_int(-(i128{1} << 126)).to_int() == -(i128{1} << 126));
    CHECK_FALSE(f80::from_int(-1).to_uint());
    CHECK_FALSE(f80::indefinite().to_int());
}

} // namespace ghoti::tests
