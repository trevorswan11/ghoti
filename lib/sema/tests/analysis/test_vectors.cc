#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

} // namespace

TEST_CASE("A runtime vector operator splats a known scalar") {
    const auto outcome{built_source(R"(
        pub const scale = fn(v: @Vector(4, i32)): @Vector(4, i32) { return v * 2 + 1; };
        pub const pick = fn(c: @Vector(4, bool), v: @Vector(4, f32)): @Vector(4, f32) {
            return @select(c, v, 0.5);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A known vector binding is built where it is bound and folds where it is used") {
    const auto outcome{built_source(R"(
        const first = fn(v: auto): i32 { return v[0]; };
        pub const f = fn(): i32 {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            const b: @Vector(4, i32) = .{ 5, 6, 7, 8 };
            let c = a + b;
            return first(a) + c[3] + (-b)[1];
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A vector's lanes are written through the whole vector") {
    const auto outcome{built_source(R"(
        pub const f = fn(i: usize): i32 {
            let mut a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            a[2] = 30;
            a[0] += 9;
            a[i] *= 10;
            return a[0] + a[i];
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A vector lane has no address") {
    const auto run{helpers::analyze_rejected(R"(
        pub const f = fn(): i32 {
            let mut a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let p = ^a[1];
            return *p;
        };
    )")};
    CHECK(run.codes() == std::vector{error::ILLEGAL_VECTOR_LANE_ADDRESS});
}

TEST_CASE("Unary operators, `and` and `or` apply lane by lane") {
    const auto outcome{built_source(R"(
        pub const f = fn(a: @Vector(4, i32), b: @Vector(4, u8)): @Vector(4, bool) {
            const n = -a;
            const m = ~a;
            const w = -%b;
            return (n > m) and !(w == b) or a == .{ 1, 2, 3, 4 };
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("Bitwise operators on known bool lanes fold as bitwise operators") {
    const auto run{helpers::analyze_accepted(R"(
        const a: @Vector(2, bool) = .{ true, false };
        const t: @Vector(2, bool) = .{ true, true };
        const u: @Vector(2, bool) = .{ false, true };
        const b = a & t;
        const c = a | u;
        const x = a ^ t;
        pub const ok: i32 = if (b[0] and !b[1] and c[0] and c[1] and !x[0] and x[1]) 1 else 0;
    )")};
    CHECK(run.int_value("ok") == 1);
}

TEST_CASE("Numeric casts convert a vector lane by lane") {
    const auto outcome{built_source(R"(
        pub const f = fn(v: @Vector(4, i32), x: @Vector(4, f32)): @Vector(4, u8) {
            const t: @Vector(4, u8) = @truncate(v);
            const i: @Vector(4, u8) = @intFromFloat(x);
            const n: @Vector(4, u8) = @intCast(v);
            return t + i + n;
        };
        pub const widen = fn(v: @Vector(2, f32)): @Vector(2, f64) { return @floatCast(v); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A vector cast needs as many lanes of a kind it converts") {
    const auto lanes{helpers::analyze_rejected(R"(
        pub const f = fn(v: @Vector(4, i32)): @Vector(2, u8) { return @truncate(v); };
    )")};
    CHECK(lanes.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(lanes.codes().front() == sema::error::TYPE_MISMATCH);

    const auto kind{helpers::analyze_rejected(R"(
        pub const f = fn(v: @Vector(4, f32)): @Vector(4, u8) { return @intCast(v); };
    )")};
    CHECK(kind.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(kind.codes().front() == sema::error::TYPE_MISMATCH);
}

TEST_CASE("`@shuffle` picks lanes of either operand by a known mask") {
    const auto outcome{built_source(R"(
        pub const f = fn(a: @Vector(2, i32), b: @Vector(4, i32)): @Vector(4, i32) {
            return @shuffle(a, b, .{ 1, -4, -1, 0 });
        };
        pub const g = fn(a: @Vector(4, i32)): @Vector(2, i32) {
            return @shuffle(a, undefined, .{ 3, 0 });
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`@shuffle` rejects a mask entry past its operand") {
    const auto run{helpers::analyze_rejected(R"(
        pub const f = fn(a: @Vector(2, i32)): @Vector(2, i32) {
            return @shuffle(a, a, .{ 0, 5 });
        };
    )")};
    CHECK(run.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(run.codes().front() == sema::error::TYPE_MISMATCH);
}

TEST_CASE("Lanes with no bits take no bitwise operator") {
    const auto op{GENERATE(as<std::string_view>{},
                           "_ = v << 1;",
                           "_ = v >> 1;",
                           "_ = v & v;",
                           "_ = v ^ v;",
                           "let mut w = v; w <<= 1; _ = &w;")};
    CAPTURE(op);
    CHECK(helpers::raised(fmt::format("pub const f = fn(v: @Vector(4, f32)): void {{ {} }};\n", op),
                          sema::error::OPERATOR_TYPE_MISMATCH));
}

TEST_CASE("A `@splat` too long to write out is filled where it runs") {
    CHECK(helpers::raised("let mut all: [4294967296]u8 = @splat(0);\n"
                          "pub const f = fn(): u8 { return all[0]; };\n",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::analyze_accepted("pub const f = fn(): u8 { let all: [4294967296]u8 = @splat(0); "
                                    "return all[0]; };\n")
              .warnings()
              .empty());
}

TEST_CASE("A long `@splat` filled where it runs still ends in its sentinel") {
    const auto stores{[](std::string_view type) {
        auto       ctx{helpers::checked_program(
            fmt::format("let mut space: {} = undefined;\n"
                        "pub const fill = fn(): void {{ space = @splat(1); }};\n",
                        type))};
        const auto text{helpers::dump_named_fn(*ctx, "fill")};
        usize      count{0};
        for (auto at{text.find("store")}; at != std::string::npos;
             at = text.find("store", at + 1)) {
            ++count;
        }
        return count;
    }};
    CHECK(stores("[16777217:0]u8") == stores("[16777217]u8") + 1);
}

} // namespace ghoti::tests
