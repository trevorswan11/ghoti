#include <string>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/module/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("An address into a local const names one place, however often it's used") {
    CHECK(helpers::compile_and_run(R"(
        const same = fn(a: ^u32, b: ^u32): bool { return @intFromPtr(a) == @intFromPtr(b); };

        pub const main = fn(): i32 {
            const arr = [_]u32{ 10, 20, 30, 40, 50 };
            const p0: ^u32 = ^arr[0];
            const p2: ^u32 = ^arr[2];
            if (!same(p0, p0)) return 1;
            if (@intFromPtr(p2) - @intFromPtr(p0) != 2 * @sizeOf(u32)) return 2;
            if (*p2 != 30) return 3;
            return 0;
        };
    )") == 0);
}

TEST_CASE("An address of a local const struct's field points into the struct") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = struct { a: u32, b: u32 };

        pub const main = fn(): i32 {
            const pair = Pair{ .a = 1, .b = 2 };
            const whole: ^Pair = ^pair;
            const second: ^u32 = ^pair.b;
            if (@intFromPtr(second) - @intFromPtr(whole) != @sizeOf(u32)) return 1;
            return @intCast(i32, *second);
        };
    )") == 2);
}

TEST_CASE("A const can't hold the address of a runtime local, and offers `let`") {
    constexpr std::string_view source{R"(pub const main = fn(): i32 {
    let arr = [_]u32{ 10, 20, 30 };
    const first: ^u32 = ^arr[0];
    return @intCast(i32, *first);
};
)"};
    mod::memory_loader         loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPTIME_MUT_NOT_FOLDABLE);
    const auto fixes{found.errors[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    CHECK(fixes[0].edits[0].replacement == "let");
    CHECK(fixes[0].edits[0].span.start.line == 2);
    CHECK(fixes[0].edits[0].span.start.column == 4);
}

} // namespace ghoti::tests
