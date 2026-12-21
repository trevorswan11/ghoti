#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A module-level initializer can't write a module-level `comptime let mut`") {
    CHECK(helpers::raised(R"(
        comptime let mut counter: i32 = 0;
        const bump = fn(): i32 { counter += 1; return counter; };
        const a = bump();
        pub const main = fn(): i32 { return a; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        comptime let mut counter: i32 = 0;
        const a = comptime blk: { counter += 1; break :blk counter; };
        pub const main = fn(): i32 { return a; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A `comptime` block and a function's own frame may write compile-time state") {
    CHECK(helpers::compile_and_run(R"(
        comptime let mut counter: i32 = 0;
        const bump = fn(): void { counter += 1; };
        comptime { bump(); bump(); }
        const local = fn(): i32 { comptime let mut n: i32 = 0; comptime { n += 2; } return n; };
        pub const main = fn(): i32 { return counter * 10 + local(); };
    )") == 22);
}

TEST_CASE("A call that reads or writes module-level compile-time state is never memoized") {
    CHECK(helpers::compile_and_run(R"(
        comptime let mut counter: i32 = 0;
        comptime let mut seen: i32 = 0;
        const get = fn(): i32 { return counter; };
        const peek = fn(): i32 { const c = counter; return c; };
        comptime { seen = get(); counter += 5; seen = seen * 10 + get() + peek(); }
        pub const main = fn(): i32 { return seen; };
    )") == 10);
}

} // namespace ghoti::tests
