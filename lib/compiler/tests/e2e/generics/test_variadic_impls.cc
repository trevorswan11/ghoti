#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A variadic impl applies to a pack constructor's instance of any arity") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(): usize; };
        const Many = fn(comptime Ts: type...): type { return struct { pub const len = Ts.len; }; };
        impl(Ts: type...) Size for Many(Ts...) {
            pub const size = fn(): usize {
                let mut total: usize = 0;
                unroll for (Ts) |T| { total += @sizeOf(T); }
                return total;
            };
        }
        pub const main = fn(): i32 { return @intCast(Many(u8, u32).size() + Many(bool).size() + Many().size()); };
    )") == 5 + 1 + 0);
}

TEST_CASE("Fixed arguments before the pack pick the instances a variadic impl covers") {
    CHECK(helpers::compile_and_run(R"(
        const First = interface { pub const first = fn(): usize; };
        const Many = fn(comptime Ts: type...): type { return struct { pub const len = Ts.len; }; };
        impl(Ts: type...) First for Many(u8, Ts...) {
            pub const first = fn(): usize { return 100 + Ts.len; };
        }
        pub const main = fn(): i32 {
            const covered = Many(u8, u32, bool).first() + Many(u8).first();
            const other = @implements(Many(u16, u8), First) or @implements(Many(), First);
            return @intCast(covered + (if (other) @as(usize, 1000) else 0));
        };
    )") == 102 + 100);
}

TEST_CASE("`where Ts...: I` holds when every element implements I") {
    const std::string defs{R"(
        const Weight = interface { pub const weight = fn(): usize; };
        impl Weight for u8 { pub const weight = fn(): usize { return 1; }; }
        impl Weight for u32 { pub const weight = fn(): usize { return 4; }; }
        const Total = interface { pub const total = fn(): usize; };
        const Many = fn(comptime Ts: type...): type { return struct { pub const len = Ts.len; }; };
        impl(Ts: type...) Total for Many(Ts...) where Ts...: Weight {
            pub const total = fn(): usize {
                let mut sum: usize = 0;
                unroll for (Ts) |T| { sum += T.weight(); }
                return sum;
            };
        }
    )"};
    CHECK(helpers::compile_and_run(defs + R"(
        pub const main = fn(): i32 {
            const no = @implements(Many(u8, bool), Total);
            return @intCast(Many(u8, u32, u8).total() + (if (no) @as(usize, 100) else 0));
        };
    )") == 6);
    const auto missing{helpers::type_check_diags(
        defs + "pub const main = fn(): i32 { return @intCast(Many(u8, bool).total()); };")};
    CHECK(missing.message_contains("'Many(u8, bool)' has no field named 'total'"));
}

TEST_CASE("A variadic impl overlaps a fixed-arity impl of the same interface") {
    CHECK(helpers::raised(R"(
        const Size = interface { pub const size = fn(): usize; };
        const Many = fn(comptime Ts: type...): type { return struct { pub const len = Ts.len; }; };
        impl(Ts: type...) Size for Many(Ts...) { pub const size = fn(): usize { return Ts.len; }; }
        impl Size for Many(u8) { pub const size = fn(): usize { return 99; }; }
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE("A variadic impl's methods are checked against `where Ts...: I`") {
    const helpers::analysis_run run{R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Total = interface { pub const total = fn(): i32; };
        const Many = fn(comptime Ts: type...): type { return struct { pub const len = Ts.len; }; };
        impl(Ts: type...) Total for Many(Ts...) where Ts...: Shape {
            pub const total = fn(): i32 {
                let mut sum: i32 = 0;
                unroll for (Ts) |T| {
                    let item: T = undefined;
                    sum += item.area() + item.volume();
                }
                return sum;
            };
        }
    )",
                                    {.check_all = true}};
    REQUIRE(run.codes() == std::vector{sema::error::BODY_EXCEEDS_BOUNDS});
    CHECK(run.out().diagnostics[0].get_message() ==
          "'impl Total for Many(Ts...)' calls `volume` on 'Ts...', which its bounds don't provide");
}

} // namespace ghoti::tests
