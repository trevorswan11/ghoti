#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view CASTS{R"(
    const word: u32 = @bitCast([4]u8{ 1, 2, 3, 4 });
    const lanes: @Vector(8, u1) = .{ 1, 0, 0, 0, 0, 0, 0, 0 };
    const byte: u8 = @bitCast(lanes);
    const wide: @Vector(200, u1) = @bitCast(@as(u200, 1 << 150));
    const back: u200 = @bitCast(wide);
    const P = packed struct { a: u60, b: u60 };
    const p: P = @bitCast(@as(u120, (3 << 60) | 5));
    const halves: [2]u64 = @bitCast(@as(u128, (7 << 64) | 9));
)"};

// The folds `CASTS` makes, checked at compile time for `triple`'s byte order
[[nodiscard]] auto folds_on(std::string_view triple, std::string_view checks) -> bool {
    const auto source{fmt::format(
        "{}\ncomptime {{\n{}\n}}\npub const main = fn(): i32 {{ return 0; }};", CASTS, checks)};
    return helpers::analysis_diagnostics(source, {}, triple).errors.empty();
}

} // namespace

TEST_CASE("A compile-time `@bitCast` of any width runs like the runtime one") {
    CHECK(helpers::compile_and_run(std::string{CASTS} + R"(
        pub const main = fn(): i32 {
            let mut out: i32 = 0;
            if (word == 0x04030201) { out += 1; }
            if (byte == 1) { out += 2; }
            if (wide[150] == 1 and wide[49] == 0) { out += 4; }
            if (back == 1 << 150) { out += 8; }
            if (p.a == 5 and p.b == 3) { out += 16; }
            if (halves[0] == 9 and halves[1] == 7) { out += 32; }
            return out;
        };
    )") == 63);
}

TEST_CASE("A compile-time `@bitCast` lays lanes out by the target's byte order") {
    CHECK(folds_on("x86_64-unknown-linux-gnu", R"(
        @assert(word == 0x04030201, "word");
        @assert(byte == 1, "byte");
        @assert(wide[150] == 1 and wide[49] == 0, "wide");
        @assert(halves[0] == 9 and halves[1] == 7, "halves");
    )"));
    // Lane zero is the most significant on a big-endian target, as LLVM lays it out
    CHECK(folds_on("powerpc64-unknown-linux-gnu", R"(
        @assert(word == 0x01020304, "word");
        @assert(byte == 0x80, "byte");
        @assert(wide[49] == 1 and wide[150] == 0, "wide");
        @assert(back == 1 << 150, "back");
        @assert(p.a == 5 and p.b == 3, "packed");
        @assert(halves[0] == 7 and halves[1] == 9, "halves");
    )"));
}

TEST_CASE("A compile-time `@memset` fills an integer past 128 bits") {
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): u256 {
            let mut a: [1]mut u256 = undefined;
            @memset(a[0..], 0xab);
            return a[0];
        };
        const v = t();
        pub const main = fn(): i32 { return @intCast(i32, v >> 248); };
    )") == 0xab);
}

} // namespace ghoti::tests
