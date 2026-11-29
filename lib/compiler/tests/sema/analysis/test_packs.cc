#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/utility.hh>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

TEST_CASE("a parameter pack function declares without error") {
    helpers::expect_accepted("const f = fn(rest...): void {};");
    helpers::expect_accepted(R"(
        const Format = interface {};
        const f = fn(rest: impl Format...): void {};
    )");
}

TEST_CASE("a parameter pack cannot appear in a fn(...): type value expression") {
    CHECK(helpers::raised("const F = fn(rest...): void;", sema::error::MALFORMED_PACK_USE));
}

TEST_CASE("a call to a pack function accepts any number of trailing arguments") {
    helpers::expect_accepted(R"(
        const f = fn(a: i32, rest...): void {};
        const use = fn(): void { f(1); f(1, 2); f(1, 2, 3); };
    )");
    CHECK(helpers::raised(R"(
        const f = fn(a: i32, rest...): void {};
        const use = fn(): void { f(); };
    )",
                          sema::error::ARITY_MISMATCH));
}

TEST_CASE("`rest.len` and `rest[k]` resolve in a pack function's body") {
    helpers::expect_accepted(R"(
        const f = fn(rest...): i32 { return @intCast(i32, rest.len); };
        const use = fn(): void { _ = f(1, 2, 3); };
    )");
    helpers::expect_accepted(R"(
        const f = fn(rest...): i32 { return rest[0] + rest[1]; };
        const use = fn(): void { _ = f(1, 2); };
    )");
}

TEST_CASE("`rest[k]` requires an in-range, compile-time constant index") {
    CHECK(helpers::raised(R"(
        const f = fn(rest...): i32 { return rest[5]; };
        const use = fn(): void { _ = f(1, 2); };
    )",
                          sema::error::PACK_INDEX_OUT_OF_RANGE));
    CHECK(helpers::raised(R"(
        const f = fn(rest...): i32 { let mut i: usize = 0; return rest[i]; };
        const use = fn(): void { _ = f(1, 2); };
    )",
                          sema::error::PACK_INDEX_NOT_CONST));
}

TEST_CASE("an `impl I...` bound is enforced against every pack argument") {
    helpers::expect_accepted(R"(
        const Format = interface { const fmt = fn(&self): i32; };
        const Good = struct {};
        impl Format for Good { const fmt = fn(&self): i32 { return 1; }; };
        const f = fn(rest: impl Format...): void {};
        const use = fn(): void { let g = Good{}; f(g, g, g); };
    )");
    CHECK(helpers::raised(R"(
        const Format = interface { const fmt = fn(&self): i32; };
        const Good = struct {};
        impl Format for Good { const fmt = fn(&self): i32 { return 1; }; };
        const f = fn(rest: impl Format...): void {};
        const use = fn(): void { let g = Good{}; f(g, 5); };
    )",
                          sema::error::UNSATISFIED_BOUND));
}

TEST_CASE("a bare parameter pack is out of position") {
    CHECK(helpers::raised(R"(
        const f = fn(rest...): void { let mut v = rest; };
        const use = fn(): void { f(1, 2); };
    )",
                          sema::error::PACK_USE_OUT_OF_POSITION));
}

TEST_CASE("`expr...` forwards a pack into another call's argument list") {
    helpers::expect_accepted(R"(
        const g = fn(rest...): void {};
        const f = fn(rest...): void { g(rest...); };
        const use = fn(): void { f(1, 2, 3); };
    )");
    helpers::expect_accepted(R"(
        const g = fn(a: i32, b: i32): void {};
        const f = fn(rest...): void { g(rest...); };
        const use = fn(): void { f(1, 2); };
    )");
}

TEST_CASE("`expr...` only expands the enclosing parameter pack") {
    CHECK(helpers::raised(R"(
        const g = fn(rest...): void {};
        const f = fn(rest...): void {
            let mut arr: [2]i32 = .{1, 2};
            g(arr...);
        };
        const use = fn(): void { f(1, 2); };
    )",
                          sema::error::PACK_EXPANSION_MISPLACED));
}

TEST_CASE("a spliced pack expansion's effective arity is checked against the callee") {
    CHECK(helpers::raised(R"(
        const g = fn(a: i32, b: i32): void {};
        const f = fn(rest...): void { g(rest...); };
        const use = fn(): void { f(1, 2, 3); };
    )",
                          sema::error::ARITY_MISMATCH));
}

TEST_CASE("An untyped literal in a pack takes its own default type, not the call's") {
    DISCARD(helpers::analyze_accepted(R"(
        const second = fn(args...): type { return @TypeOf(args[1]); };
        const count = fn(args...): u32 { return args[0] + @intCast(u32, args[1]); };
        comptime { @assert(second(@as(u32, 1), 3) == i32); }
        pub const main = fn(): u32 {
            let x: u32 = 1;
            return count(x, 3);
        };
    )"));

    const auto run{helpers::analyze_rejected(R"(
        const pick = fn(args...): u32 { return args[1]; };
        pub const main = fn(): u32 {
            let x: u32 = 1;
            return pick(x, 3);
        };
    )")};
    CHECK(run.codes() == std::vector{sema::error::RETURN_TYPE_MISMATCH});
}

TEST_CASE("A pack has no field but `len`") {
    CHECK(helpers::raised(R"(
        const f = fn(rest...): usize { return rest.foo; };
        pub const main = fn(): i32 { _ = f(1, 2); return 0; };
    )",
                          sema::error::MALFORMED_PACK_USE));
}

} // namespace ghoti::tests
