#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/formatter.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view POINT{R"(
    const O = union(enum) { some: i32, none: void };
    const P = struct { pub x: i32, pub y: i32, pub tag: O = .none };
)"};

[[nodiscard]] auto runs(std::string_view body) -> u32 {
    return helpers::compile_and_run(fmt::format("{}\n{}", POINT, body));
}

} // namespace

TEST_CASE("`with` copies a struct with the listed fields replaced") {
    SECTION("at runtime, leaving the base alone") {
        CHECK(runs(R"(
            pub const main = fn(): i32 {
                let p = P{ .x = 1, .y = 2 };
                let q = p with .{ .x = 30, .tag = .{ .some = 7 } };
                let t = match (q.tag) { .some(|v|) => v, .none => 0 };
                return q.x + q.y + p.x * 100 + t * 10;
            };
        )") == 202);
    }

    SECTION("folded at module scope") {
        CHECK(runs(R"(
            const base = P{ .x = 4, .y = 5 };
            const moved = base with .{ .y = 50 };
            pub const main = fn(): i32 {
                // An array's length is known at compile time
                let bytes: [moved.y]u8 = undefined;
                return @as(i32, @intCast(bytes.len)) + moved.x;
            };
        )") == 54);
    }

    SECTION("through a reference, which is read and copied") {
        CHECK(runs(R"(
            const shifted = fn(p: &P): P {
                return p with .{ .x = p.x + 1 };
            };
            pub const main = fn(): i32 {
                let mut p = P{ .x = 1, .y = 2 };
                let q = shifted(&p);
                p.x = 100;
                return q.x * 10 + q.y;
            };
        )") == 22);
    }

    SECTION("chained, and binding tighter than an operator") {
        CHECK(runs(R"(
            pub const main = fn(): i32 {
                let p = P{ .x = 1, .y = 2 };
                let q = p with .{ .x = 3 } with .{ .y = 4 };
                // `.x` reads the copy, and `*` waits for it
                return q.x * 10 + q.y + p with .{ .x = 9 }.x * 10;
            };
        )") == 124);
    }

    SECTION("in a bit-packed struct") {
        CHECK(helpers::compile_and_run(R"(
            const F = packed struct { pub a: u3, pub b: u5 };
            pub const main = fn(): i32 {
                let f = F{ .a = 1, .b = 2 };
                let g = f with .{ .b = 31 };
                return @as(i32, g.a) * 100 + @as(i32, g.b);
            };
        )") == 131);
    }

    SECTION("running the base once, before the replacements in written order") {
        CHECK(runs(R"(
            const make = fn(n: &mut i32): P {
                n = n * 10 + 1;
                return P{ .x = 0, .y = 0 };
            };
            const step = fn(n: &mut i32, d: i32): i32 {
                n = n * 10 + d;
                return d;
            };
            pub const main = fn(): i32 {
                let mut n: i32 = 0;
                let q = make(&mut n) with .{ .y = step(&mut n, 2), .x = step(&mut n, 3) };
                return n + q.x + q.y;
            };
        )") == 123 + 5);
    }
}

TEST_CASE("`with` is rejected where it can't replace fields") {
    const auto rejects{[](std::string_view body, sema::error code) {
        return helpers::raised(fmt::format("{}\n{}", POINT, body), code);
    }};
    CHECK(rejects("pub const main = fn(): i32 { let o: O = .none; let p = o with .{ .some = 1 }; "
                  "return 0; };",
                  sema::error::TYPE_MISMATCH));
    CHECK(rejects("pub const main = fn(): i32 { let n: i32 = 1; let m = n with .{ .x = 1 }; "
                  "return m; };",
                  sema::error::TYPE_MISMATCH));
    CHECK(rejects("pub const main = fn(): i32 { let p = P{ .x = 1, .y = 2 }; "
                  "let q = p with .{ .z = 1 }; return q.x; };",
                  sema::error::UNKNOWN_FIELD));
    CHECK(rejects("pub const main = fn(): i32 { let p = P{ .x = 1, .y = 2 }; "
                  "let q = p with .{ .x = 1, .x = 2 }; return q.x; };",
                  sema::error::DUPLICATE_FIELD));
    CHECK(rejects("pub const main = fn(): i32 { let p = P{ .x = 1, .y = 2 }; "
                  "let q = p with .{}; return q.x; };",
                  sema::error::ARITY_MISMATCH));
    CHECK(rejects("pub const main = fn(): i32 { let p = P{ .x = 1, .y = 2 }; "
                  "let q = p with .{ 1 }; return q.x; };",
                  sema::error::TYPE_MISMATCH));

    const auto other{helpers::make_vector<helpers::mock_file>(
        helpers::mock_file{"other.gh",
                           "pub const T = struct { pub shown: i32, hidden: i32 };\n"
                           "pub const make = fn(): T { return .{ .shown = 1, .hidden = 2 }; };\n",
                           "other"})};
    CHECK(helpers::raised("import other;\npub const main = fn(): i32 {\n"
                          "    let t = other.make() with .{ .hidden = 3 };\n"
                          "    return t.shown;\n"
                          "};\n",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          other));
    CHECK_FALSE(helpers::raised("import other;\npub const main = fn(): i32 {\n"
                                "    let t = other.make() with .{ .shown = 3 };\n"
                                "    return t.shown;\n"
                                "};\n",
                                sema::error::ILLEGAL_PRIVATE_ACCESS,
                                other));
}

TEST_CASE("`with` is an identifier everywhere but before `.{`") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { pub with: i32 };
        pub const main = fn(): i32 {
            let with: i32 = 2;
            let p = P{ .with = with };
            let q = p with .{ .with = with + p.with };
            return q.with;
        };
    )") == 4);
}

TEST_CASE("`with` formats with its overrides opening on the base's line") {
    helpers::round_trips("const q = p with .{ .x = 3 };");
    helpers::round_trips("const q = (a + b) with .{ .x = 3 } with .{ .y = 4 };");
    helpers::round_trips("const q = -p with .{ .x = 1 }.len();");
    const auto broken{helpers::format_source(
        "const q = some_long_base_value_name with .{ .first_field = 1, .second_field = 2, "
        ".third_field = 3 };\n",
        60)};
    CHECK(broken == "const q = some_long_base_value_name with .{\n"
                    "    .first_field = 1,\n"
                    "    .second_field = 2,\n"
                    "    .third_field = 3,\n"
                    "};\n");
    CHECK(helpers::format_source(broken, 60) == broken);
}

} // namespace ghoti::tests
