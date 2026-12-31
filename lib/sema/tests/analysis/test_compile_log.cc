#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/analysis_run.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// The `@compileLog` messages a program reports in order, after checking it has no errors
[[nodiscard]] auto logs_of(std::string_view source) -> std::vector<std::string> {
    const auto run{helpers::analyze_accepted(source)};
    for (const auto& w : run.out().warnings) {
        CHECK(w.get_error() == error::COMPILE_LOG);
        CHECK(w.to_formattable().level == diagnostic_level::INFO);
    }
    return run.warnings();
}

} // namespace

TEST_CASE("`@compileLog` prints its message and the build goes on") {
    CHECK(logs_of(R"(
        pub const main = fn(): i32 {
            @compileLog("hello");
            return 0;
        };
    )") == std::vector<std::string>{"hello"});
}

TEST_CASE("`@compileLog` folds a message built at compile time") {
    SECTION("Concatenated strings") {
        CHECK(logs_of(R"(
            const Point = struct { x: i32, y: i32 };
            pub const main = fn(): i32 {
                @compileLog("type " ++ @typeName(Point));
                return 0;
            };
        )") == std::vector<std::string>{"type Point"});
    }

    SECTION("An array a compile-time call returns") {
        CHECK(logs_of(R"(
            const greet = fn(): [2]u8 { return .{ 104, 105 }; };
            const Bytes: [3]u8 = .{ 97, 98, 99 };
            pub const main = fn(): i32 {
                @compileLog(greet());
                @compileLog(Bytes);
                @compileLog(Bytes[1..]);
                return 0;
            };
        )") == std::vector<std::string>{"hi", "abc", "bc"});
    }
}

TEST_CASE("`@compileLog` logs once for each instantiation and text") {
    CHECK(logs_of(R"(
        const size = fn(comptime T: type): usize {
            @compileLog("sizing " ++ @typeName(T));
            return @sizeOf(T);
        };
        const a = size(i32);
        const b = size(u8);
        const c = size(i32);
        pub const main = fn(): i32 { return @intCast(a + b + c); };
    )") == std::vector<std::string>{"sizing i32", "sizing u8"});
}

TEST_CASE("A function run at compile time and analyzed for runtime logs once") {
    CHECK(logs_of(R"(
        const twice = fn(x: i32): i32 {
            @compileLog("twice");
            return x * 2;
        };
        const K = twice(2);
        pub const main = fn(): i32 { let mut n: i32 = K; return twice(n); };
    )") == std::vector<std::string>{"twice"});
}

TEST_CASE("`@compileLog` rejects a message it can't know") {
    SECTION("A runtime string") {
        const auto run{helpers::analyze_rejected(R"(
            const log = fn(s: []u8): void { @compileLog(s); };
            pub const main = fn(): i32 {
                let mut buf: [1]u8 = .{ 120 };
                log(buf[..]);
                return 0;
            };
        )")};
        CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
        CHECK(run.codes().front() == sema::error::COMPTIME_EVALUATION_FAILED);
    }

    SECTION("No message") {
        const auto run{helpers::analyze_rejected(R"(
            pub const main = fn(): i32 { @compileLog(); return 0; };
        )")};
        CHECK(run.codes() == std::vector{error::ARITY_MISMATCH});
    }

    SECTION("A message whose evaluation failed reports only that failure") {
        const auto run{helpers::analyze_rejected(R"(
            const bad = fn(): [1]u8 { @compileError("broken"); };
            pub const main = fn(): i32 { @compileLog(bad()); return 0; };
        )")};
        CHECK(run.codes() == std::vector{error::COMPILE_ERROR_REACHED});
    }
}

TEST_CASE("Naming a type leaves alone the `@compileLog` of a default nothing uses") {
    constexpr std::string_view NAMED{R"(
        const made = fn(): type {
            return struct { a: i32 = blk: { @compileLog("used"); break :blk 1; }, b: i32 };
        };
        const Of = fn(comptime T: type, comptime o: T): type { return struct { v: i32 }; };
        pub const main = fn(): i32 {
            const T = made();
            let w: Of(T, .{ .a = 2, .b = 3 }) = .{ .v = 0 };
    )"};
    CHECK(logs_of(fmt::format("{}return w.v; }};", NAMED)).size() <= 1);
    // One that is used says so, though the name was read first
    CHECK(logs_of(fmt::format("{}let t: T = .{{ .b = 0 }}; return w.v + t.a; }};", NAMED)) ==
          std::vector<std::string>{"used"});
}

} // namespace ghoti::tests
