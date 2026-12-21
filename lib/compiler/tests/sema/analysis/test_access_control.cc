#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using helpers::mock_file;

TEST_CASE("Cross-module public vs private declaration access") {
    constexpr std::string_view math_gh{R"(
        pub const add = fn(a: i32, b: i32): i32 { return a + b; };
        const secret = 42;
    )"};

    SECTION("Private declaration access fails") {
        helpers::expect_diagnostics(R"(import "math.gh" as math; const res = math.secret;)",
                                    {mock_file{.path = "math.gh", .source = math_gh}},
                                    sema::diagnostic{
                                        sema::error::ILLEGAL_PRIVATE_ACCESS,
                                        std::pair{0UZ, 42UZ},
                                    });
    }
}

TEST_CASE("Cross-module public vs private struct field and member access") {
    constexpr std::string_view point_gh{R"(
        pub const Point = struct {
            pub x: i32,
            y: i32,
            pub const get_origin = fn(): i32 { return 0; };
            const secret_helper = fn(): i32 { return -1; };
        };
        pub const make_point = fn(): Point {
            return Point{ .x = 10, .y = 20 };
        };
    )"};

    SECTION("Public field and member access succeeds") {
        helpers::expect_accepted(
            R"(import "point.gh" as point;
               const p = point.make_point();
               const px = p.x;
               const zero_fn = point.Point.get_origin;)",
            {mock_file{.path = "point.gh", .source = point_gh}});
    }

    SECTION("Private struct field access across modules fails") {
        helpers::expect_diagnostics(
            R"(import "point.gh" as point;
               const p = point.make_point();
               const py = p.y;)",
            {mock_file{.path = "point.gh", .source = point_gh}},
            sema::diagnostic{
                sema::error::ILLEGAL_PRIVATE_ACCESS,
                std::pair{2UZ, 27UZ},
            });
    }

    SECTION("Private struct member access across modules fails") {
        helpers::expect_diagnostics(
            R"(import "point.gh" as point; const p = point.Point.secret_helper;)",
            {mock_file{.path = "point.gh", .source = point_gh}},
            sema::diagnostic{
                sema::error::ILLEGAL_PRIVATE_ACCESS,
                std::pair{0UZ, 49UZ},
            });
    }
}

TEST_CASE("Cross-module public vs private enum member access") {
    constexpr std::string_view color_gh{R"(
        pub const Color = enum {
            RED,
            GREEN,
            BLUE,
            pub const get_default = fn(): Color { return Color.RED; };
            const secret_code = fn(): i32 { return 42; };
        };
    )"};

    SECTION("Public enum member access succeeds") {
        helpers::expect_accepted(
            R"(import "color.gh" as color;
               const c = color.Color.get_default;
               const r = color.Color.RED;)",
            {mock_file{.path = "color.gh", .source = color_gh}});
    }

    SECTION("Private enum member access across modules fails") {
        helpers::expect_diagnostics(
            R"(import "color.gh" as color; const code = color.Color.secret_code;)",
            {mock_file{.path = "color.gh", .source = color_gh}},
            sema::diagnostic{
                sema::error::ILLEGAL_PRIVATE_ACCESS,
                std::pair{0UZ, 52UZ},
            });
    }
}

TEST_CASE("Cross-module public vs private union member access") {
    constexpr std::string_view data_gh{R"(
        pub const Value = union(enum) {
            int_val: i32,
            pub const get_zero = fn(): i32 { return 0; };
            const secret_tag = fn(): i32 { return 99; };
        };
    )"};

    SECTION("Public union member access succeeds") {
        helpers::expect_accepted(R"(import "data.gh" as data; const z = data.Value.get_zero;)",
                                 {mock_file{.path = "data.gh", .source = data_gh}});
    }

    SECTION("Private union member access across modules fails") {
        helpers::expect_diagnostics(R"(import "data.gh" as data; const t = data.Value.secret_tag;)",
                                    {mock_file{.path = "data.gh", .source = data_gh}},
                                    sema::diagnostic{
                                        sema::error::ILLEGAL_PRIVATE_ACCESS,
                                        std::pair{0UZ, 46UZ},
                                    });
    }
}

TEST_CASE("Cross-module re-exported symbol access") {
    constexpr std::string_view io_gh{R"(
        pub const println = fn(s: []u8): void {};
    )"};

    constexpr std::string_view std_priv_gh{R"(
        import "io.gh" as io;
    )"};

    SECTION("Private import access from outer module fails") {
        helpers::expect_diagnostics(R"(import "std.gh" as std; const f = std.io.println;)",
                                    {mock_file{.path = "std.gh", .source = std_priv_gh},
                                     mock_file{.path = "io.gh", .source = io_gh}},
                                    sema::diagnostic{
                                        sema::error::ILLEGAL_PRIVATE_ACCESS,
                                        std::pair{0UZ, 37UZ},
                                    });
    }
}

} // namespace ghoti::tests
