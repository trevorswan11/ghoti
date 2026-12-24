#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// An atomic operation through `p` in a function's body
[[nodiscard]] auto on_pointer(std::string_view body) -> std::string {
    return fmt::format("const f = fn(p: ^mut i32): void {{ {} }};", body);
}

} // namespace

TEST_CASE("@atomicLoad rejects a non-compile-time order argument") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^mut i32, ord: builtin.MemoryOrder): void { _ = @atomicLoad(i32, p, ord); "
        "};",
        sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 84UZ}});
}

TEST_CASE("@atomicLoad rejects an invalid memory order") {
    helpers::expect_diagnostics(on_pointer("_ = @atomicLoad(i32, p, builtin.MemoryOrder.release);"),
                                sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 77UZ}});
}

TEST_CASE("@atomicStore rejects an invalid memory order") {
    helpers::expect_diagnostics(on_pointer("@atomicStore(p, 1, builtin.MemoryOrder.acquire);"),
                                sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 72UZ}});
}

TEST_CASE("@cmpxchgWeak rejects a release fail_order") {
    const auto src{
        on_pointer("let mut out: i32 = 0; _ = @cmpxchgWeak(i32, p, 0, 1, "
                   "builtin.MemoryOrder.seq_cst, builtin.MemoryOrder.release, &mut out);")};
    helpers::expect_diagnostics(
        src, sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 135UZ}});
}

TEST_CASE("@atomicRmw takes only the operations its operand's kind has") {
    struct probe {
        std::string_view type;
        std::string_view op;
    };
    const auto [type, op]{GENERATE(probe{"f32", "band"},
                                   probe{"f64", "umax"},
                                   probe{"bool", "nand"},
                                   probe{"bool", "max"},
                                   probe{"^mut u8", "add"})};
    const auto head{
        fmt::format("const f = fn(p: ^mut {0}, v: {0}): void {{ _ = @atomicRmw({0}, p, ", type)};
    helpers::expect_diagnostics(
        fmt::format("{}.{}, v, .seq_cst); }};", head, op),
        sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, head.size()}});
}

TEST_CASE("@atomicRmw takes every operation a kind of operand has") {
    helpers::expect_accepted(R"(
        pub const f = fn(i: ^mut u16, s: ^mut i64, b: ^mut bool, x: ^mut f32, p: ^mut ^u8): void {
            unroll for ([_]builtin.AtomicRmwOp{ .xchg, .add, .sub, .band, .nand, .bor, .bxor, .max, .min, .umax, .umin }) |op| {
                _ = @atomicRmw(u16, i, op, 1, .seq_cst);
                _ = @atomicRmw(i64, s, op, 1, .seq_cst);
            }
            unroll for ([_]builtin.AtomicRmwOp{ .xchg, .band, .bor, .bxor }) |op| {
                _ = @atomicRmw(bool, b, op, true, .seq_cst);
            }
            unroll for ([_]builtin.AtomicRmwOp{ .xchg, .add, .sub, .max, .min }) |op| {
                _ = @atomicRmw(f32, x, op, 1.5, .seq_cst);
            }
            _ = @atomicRmw(^u8, p, .xchg, *p, .seq_cst);
        };
    )");
}

TEST_CASE("The atomic builtins run at compile time as the plain accesses they are") {
    helpers::expect_accepted(R"(
        const run = fn(): u32 {
            let mut x: u8 = 250;
            let a = @atomicRmw(u8, ^mut x, .add, 10, .seq_cst);
            let b = @atomicRmw(u8, ^mut x, .max, 200, .seq_cst);
            let c = @atomicRmw(u8, ^mut x, .nand, 0x0f, .seq_cst);
            @atomicStore(^mut x, c, .release);
            let mut seen: u8 = 0;
            let won = @cmpxchgStrong(u8, ^mut x, 200, 7, .seq_cst, .seq_cst, &mut seen);
            let lost = @cmpxchgWeak(u8, ^mut x, 200, 9, .seq_cst, .seq_cst, &mut seen);
            if (!won or lost) return 0;
            @fence(.seq_cst);
            return @as(u32, a) + @as(u32, b) * 1000 + @as(u32, seen) * 1000000
                + @as(u32, @atomicLoad(u8, ^mut x, .acquire)) * 10000000;
        };
        comptime { @assert(run() == 250 + 4 * 1000 + 7 * 1000000 + 7 * 10000000); }

        const signs = fn(): i8 {
            let mut s: i8 = -5;
            let kept = @atomicRmw(i8, ^mut s, .umax, 3, .seq_cst);
            _ = @atomicRmw(i8, ^mut s, .min, -9, .seq_cst);
            _ = @atomicRmw(i8, ^mut s, .umin, 100, .seq_cst);
            return kept + s;
        };
        comptime { @assert(signs() == -5 + 100); }

        const others = fn(): bool {
            let mut b = false;
            let was = @atomicRmw(bool, ^mut b, .bor, true, .seq_cst);
            let mut f: f32 = 1.5;
            _ = @atomicRmw(f32, ^mut f, .add, 2.5, .seq_cst);
            let mut found: f32 = 0;
            let won = @cmpxchgStrong(f32, ^mut f, 4.0, 8.0, .seq_cst, .seq_cst, &mut found);
            return !was and b and won and found == 4.0 and f == 8.0;
        };
        comptime { @assert(others()); }
    )");
}

TEST_CASE("@atomicLoad rejects a non-native-width operand type") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^mut u3): void { _ = @atomicLoad(u3, p, builtin.MemoryOrder.seq_cst); };",
        sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 53UZ}});
}

} // namespace ghoti::tests
