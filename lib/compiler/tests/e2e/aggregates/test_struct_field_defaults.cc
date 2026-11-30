#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using helpers::mock_file;

TEST_CASE("A struct literal applies `= default` for every omitted field") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { pub a: i32, pub b: i32 = 42, pub c: i32 = 7 };
        pub const main = fn(): i32 {
            let mut p = P{ .a = 1 };
            return p.a + p.b + p.c;
        };
    )") == 50);
}

TEST_CASE("An explicitly-provided field overrides its default") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { pub a: i32 = 1, pub b: i32 = 2 };
        pub const main = fn(): i32 {
            let mut p = P{ .b = 99 };
            return p.a + p.b;
        };
    )") == 100);
}

TEST_CASE("Field defaults survive a `.{ ... }` implicit-type literal") {
    CHECK(helpers::compile_and_run(R"(
        const Cfg = struct { pub retries: i32 = 3, pub verbose: bool = true };
        const use_cfg = fn(c: Cfg): i32 {
            return c.retries + (if (c.verbose) 10 else 0);
        };
        pub const main = fn(): i32 {
            return use_cfg(.{});
        };
    )") == 13);
}

TEST_CASE("A defaulted slice field is initialized, not garbage") {
    CHECK(helpers::compile_and_run(R"(
        const Buf = struct { pub data: []mut u8, pub pos: usize = 0 };
        const room = fn(b: &Buf): usize { return b.data.len - b.pos; };
        pub const main = fn(): i32 {
            let mut backing: [16]mut u8 = undefined;
            let mut b = Buf{ .data = backing };
            return @intCast(i32, b.pos) * 100 + @intCast(i32, room(&b));
        };
    )") == 16);
}

TEST_CASE("A field default that references another module resolves") {
    constexpr std::string_view opts_gh{R"(
        pub const LIMIT = 256;
        pub const Options = struct { pub name: []u8, pub cap: i32 = LIMIT };
    )"};

    CHECK(helpers::compile_and_run(
              R"(
            import "opts.gh" as opts;
            pub const main = fn(): i32 {
                let mut o = opts.Options{ .name = "x" };
                return o.cap - 200;
            };
        )",
              {mock_file{"opts.gh", opts_gh, "opts"}}) == 56);
}

TEST_CASE("A runtime field default from another module runs where the value is built") {
    constexpr std::string_view lib_gh{R"(
        let mut counter: i32 = 0;
        const bump = fn(): i32 { counter += 1; return counter * 10; };
        const helper = fn(x: i32): i32 { return x + 1; };
        pub const Cfg = struct {
            pub a: i32 = bump(),
            pub b: i32 = helper(4),
            pub c: i32 = if (counter > 0) 7 else 9,
        };
    )"};

    CHECK(helpers::compile_and_run(
              R"(
            import "lib.gh" as lib;
            const helper = fn(x: i32): i32 { return x * 1000; };
            pub const main = fn(): i32 {
                let x = lib.Cfg{};
                let y = lib.Cfg{ .b = 1 };
                return x.a + x.b + x.c + y.a + y.b;
            };
        )",
              {mock_file{"lib.gh", lib_gh, "lib"}}) == 10 + 5 + 7 + 20 + 1);
}

} // namespace ghoti::tests
