#include <algorithm>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`.tag(x)` builds a tagged union's variant, and `.tag` one that holds nothing (#1056)") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { bad, worse };
        const Shape = union(enum) { circle: f32, square: i32, empty: void };
        const pick = fn(n: i32): builtin.Result(i32, E) {
            if (n < 0) return .err(.bad);
            return .ok(n * 2);
        };
        const first = fn(o: builtin.Option(i32)): i32 {
            return match (o) { .some(|x|) => x, .none => 0 };
        };

        pub const main = fn(): i32 {
            let a: builtin.Option(i32) = .some(5);
            let b: builtin.Option(i32) = .none;
            let r: builtin.Result(void, E) = .ok;
            let s: Shape = .square(3);
            let mut total: i32 = first(a) + first(b) + first(.some(20));
            match (r) { .ok => total += 10, .err => {} }
            match (s) { .square(|n|) => total += n, _ => {} }
            match (pick(4)) { .ok(|v|) => total += v, .err => {} }
            match (pick(-1)) { .ok => {}, .err(|e|) => if (e == .bad) { total += 100; } }
            if (a == .some(5)) total += 1;
            return total;
        };
    )") == 5 + 20 + 10 + 3 + 8 + 100 + 1);
}

TEST_CASE("`.tag(x)` builds a variant at compile time, and settles a `Ctor(auto)` parameter") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(o: builtin.Option(auto)): i32 {
            return match (o) { .some(|x|) => @intCast(x * 2), .none => 0 };
        };
        const C: builtin.Option(i32) = .some(7);
        pub const main = fn(): i32 {
            const k = twice(.some(@as(u8, 4)));
            return match (C) { .some(|x|) => x, .none => 0 } + k;
        };
    )") == 15);
}

TEST_CASE("`.tag(x)` checks its argument and arity against the variant") {
    const auto wrong{helpers::type_check_diags(
        "pub const main = fn(): i32 { let a: builtin.Option(i32) = .some(true); _ = a; return 0; "
        "};")};
    CHECK(std::ranges::contains(wrong.codes, sema::error::TYPE_MISMATCH));
    CHECK(wrong.message_contains("in call to '.some'"));

    CHECK(helpers::raised("pub const main = fn(): i32 { let a: builtin.Option(i32) = .some(1, 2); "
                          "_ = a; return 0; };",
                          sema::error::ARITY_MISMATCH));
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { let a: builtin.Option(i32) = .some(); _ = a; return 0; };",
        sema::error::ARITY_MISMATCH));
}

TEST_CASE("`.tag(x)` is an error where an impl's method has the variant's name too") {
    const auto clash{helpers::type_check_diags(R"(
        const Named = interface { pub const v = fn(x: i32): @This(); };
        const U = union(enum) { v: i32, w: void };
        impl Named for U { pub const v = fn(x: i32): U { return .{ .w = {} }; }; }
        pub const main = fn(): i32 { let u: U = .v(1); _ = u; return 0; };
    )")};
    CHECK(clash.message_contains("could build the variant 'v' of 'U' or call its declaration 'v'"));
}

TEST_CASE("Option and Result's `.of`, `.empty`, `.fail` and `.done` are deprecated") {
    for (
        const auto* source : {
            "pub const main = fn(): i32 { let a: builtin.Option(i32) = .of(1); _ = a; return 0; };",
            "pub const main = fn(): i32 { let a: builtin.Option(i32) = .empty; _ = a; return 0; };",
            "pub const main = fn(): i32 { let a: builtin.Result(i32, bool) = .fail(true); _ = a; "
            "return 0; };",
            "pub const main = fn(): i32 { let a: builtin.Result(void, bool) = .done; _ = a; return "
            "0; };",
        }) {
        const helpers::analysis_run run{source,
                                        {.deprecated_policy = sema::deprecation_policy::DENY}};
        CHECK(run.codes() == std::vector{sema::error::DEPRECATED_USE});
    }
}

} // namespace ghoti::tests
