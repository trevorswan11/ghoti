#include <string>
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
        const Buf = struct<'r> { pub data: []'r mut u8, pub pos: usize = 0 };
        const room = fn(b: &Buf): usize { return b.data.len - b.pos; };
        pub const main = fn(): i32 {
            let mut backing: [16]u8 = undefined;
            let mut b = Buf{ .data = backing[..] };
            return @intCast(i32, b.pos) * 100 + @intCast(i32, room(&b));
        };
    )") == 16);
}

TEST_CASE("A field default that references another module resolves") {
    constexpr std::string_view opts_gh{R"(
        pub const LIMIT = 256;
        pub const Options = struct<'r> { pub name: []'r u8, pub cap: i32 = LIMIT };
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

TEST_CASE("A field default reads the struct-valued comptime param its type was made with") {
    constexpr std::string_view prelude{R"(
        const Config = struct { safety: bool = true, slab: usize = 64 };
        const Pool = fn(comptime c: Config): type { return struct { n: usize = c.slab }; };
    )"};
    const auto                 run{[&](std::string_view config) {
        return helpers::compile_and_run(std::string{prelude} + "pub const main = fn(): i32 {\n" +
                                        "    let p: Pool(" + std::string{config} + ") = .{};\n" +
                                        "    return @intCast(p.n);\n};\n");
    }};

    CHECK(run(".{ .slab = 5 }") == 5);
    CHECK(run(".{}") == 64);
    CHECK(run(".{ .safety = false }") == 64);
}

TEST_CASE("A captured field default is right at compile time, at runtime, and beside a given one") {
    CHECK(helpers::compile_and_run(R"(
        const Config = struct { safety: bool = true, slab: usize = 64 };
        const twice = fn(x: usize): usize { return x * 2; };
        const Pool = fn(comptime c: Config): type {
            return struct { n: usize = c.slab, m: usize = twice(c.slab) };
        };
        const k: usize = comptime blk: { let p: Pool(.{ .slab = 3 }) = .{}; break :blk p.n + p.m; };
        pub const main = fn(): i32 {
            let a: Pool(.{ .slab = 5 }) = .{ .m = 10 };
            let b: Pool(.{ .slab = 1 }) = .{};
            return @intCast(a.n + a.m + b.n + b.m + k);
        };
    )") == 5 + 10 + 1 + 2 + 9);
}

TEST_CASE("A captured field default from another module reads its own capture") {
    constexpr std::string_view lib_gh{R"(
        pub const Config = struct { pub slab: usize = 64 };
        pub const Pool = fn(comptime c: Config): type { return struct { pub n: usize = c.slab }; };
    )"};

    CHECK(helpers::compile_and_run(
              R"(
            import "lib.gh" as lib;
            pub const main = fn(): i32 {
                let a: lib.Pool(.{ .slab = 7 }) = .{};
                let b: lib.Pool(.{}) = .{};
                return @intCast(a.n + b.n);
            };
        )",
              {mock_file{"lib.gh", lib_gh, "lib"}}) == 71);
}

TEST_CASE("A branch's untyped literal fills its field defaults once the merge types it") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { h: i32, w: i32 = 5 };
        const Pick = union(enum) { a: i32, b: void };
        const by_if = fn(hi: bool): P {
            return if (hi) .{ .h = 10 } else .{ .h = 20, .w = 7 };
        };
        const by_match = fn(p: Pick): P {
            return match (p) {
                .a(|h|) => .{ .h = h },
                .b => .{ .h = 0, .w = 1 },
            };
        };
        pub const main = fn(): i32 {
            let flag = true;
            let p: P = if (flag) .{ .h = 1 } else .{ .h = 2 };
            let q = by_if(false);
            let r = by_match(.{ .a = 3 });
            return p.h + p.w + by_if(true).w + q.w + r.h + r.w;
        };
    )") == 1 + 5 + 5 + 7 + 3 + 5);
}

} // namespace ghoti::tests
