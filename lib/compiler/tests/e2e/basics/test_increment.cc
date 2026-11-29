#include <algorithm>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`++` and `--` step a variable, yielding the new value before it and the old after") {
    // Each is exactly `x += 1` or `x -= 1` (#488)
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut i: i32 = 5;
            let a = i++;
            let b = ++i;
            let c = i--;
            let d = --i;
            i++;
            ++i;
            return if (a == 5 and b == 7 and c == 7 and d == 5 and i == 7) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("`++` in an index, an argument and a loop's continue expression") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(x: i32, y: i32): i32 { return x * 2 + y; };
        pub const main = fn(): i32 {
            let mut xs: [4]mut i32 = .{ 0, 0, 0, 0 };
            let mut i: usize = 0;
            xs[i++] = 3;
            xs[i++] = 4;
            let mut j: i32 = 1;
            let k: i32 = 10;
            let t = twice(j++, k);
            let mut n: usize = 0;
            while (n < 3) : (n++) { xs[3] += 1; }
            return xs[0] + xs[1] + xs[3] + @intCast(i32, i) + t + j;
        };
    )") == 3 + 4 + 3 + 2 + 12 + 2);
}

TEST_CASE("Infix `++` still concatenates, and `- -x` is double negation") {
    CHECK(helpers::compile_and_run(R"(
        const joined = [_]i32{ 1, 2 } ++ [_]i32{ 3 };
        pub const main = fn(): i32 {
            let mut x: i32 = 4;
            let negated = - -x;
            return joined[2] + @as(i32, joined.len) + negated;
        };
    )") == 3 + 3 + 4);
}

TEST_CASE("`++` and `--` on something other than an integer variable are rejected") {
    const auto body{GENERATE(std::string_view{"let mut f: f32 = 1.0; f++;"},
                             std::string_view{"let x: i32 = 1; x++;"},
                             std::string_view{"5++;"})};
    INFO(body);
    helpers::expect_compile_error(
        fmt::format("pub const main = fn(): i32 {{ {} return 0; }};", body));
}

TEST_CASE("A stepped variable can't also be used elsewhere in the same expression") {
    // There is no evaluation order to remember
    const auto body{GENERATE(std::string_view{"xs[i++] = i;"},
                             std::string_view{"_ = add(i++, i);"},
                             std::string_view{"i = i++;"})};
    INFO(body);
    const auto [ctx, idx]{helpers::expect_compile_error(fmt::format(R"(
        const add = fn(a: usize, b: usize): usize {{ return a + b; }};
        pub const main = fn(): i32 {{
            let mut xs: [4]mut usize = .{{ 0, 0, 0, 0 }};
            let mut i: usize = 0;
            {}
            return 0;
        }};
    )",
                                                                    body))};
    const auto& diags{ctx->root_mod.diagnostics.as<sema::diagnostics>()};
    CHECK(std::ranges::any_of(diags, [](const auto& diag) {
        return diag.get_error() == sema::error::STEPPED_VARIABLE_REUSED;
    }));
}

} // namespace ghoti::tests
