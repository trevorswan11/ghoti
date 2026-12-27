#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "ghoti/config.h"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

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

namespace {

#if GHOTI_WINDOWS
const std::filesystem::path ROOT{"C:/tree"};
#else
const std::filesystem::path ROOT{"/tree"};
#endif

// `use` in the file `at` of a tree whose `geo/shape.gh` declares names at each level
[[nodiscard]] auto used_from(std::string_view at, std::string_view use)
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(ROOT / "app/geo/mod.gh", "pub const root = 1;");
    loader.add(ROOT / "app/geo/shape.gh", R"(
        pub(mod) const in_mod = 1;
        pub(package) const in_package = 2;
        pub(mod) import "../near.gh" as near;
        pub const Shape = struct {
            pub(mod) a: i32 = 1,
            pub(package) b: i32 = 2,
            pub c: i32 = 3,
            pub(mod) const hidden = fn(&self): i32 { return self.a; };
            pub(package) const shared = fn(): i32 { return 4; };
        };
        pub const Seen = interface {
            pub(mod) const seen = fn(&self): i32;
            pub const shown = fn(&self): i32;
        };
        impl Seen for Shape {
            pub const seen = fn(&self): i32 { return self.a; };
            pub const shown = fn(&self): i32 { return self.c; };
        }
    )");
    loader.add(ROOT / "app/near.gh", "pub const one = 1;");
    loader.add(ROOT / "lib/root.gh", "pub const two = 2;");
    const std::string_view path{at == "sibling" ? "app/geo/other.gh"
                                : at == "below" ? "app/geo/deep/er.gh"
                                : at == "above" ? "app/main.gh"
                                                : "lib/far.gh"};
    const std::string_view shape{at == "sibling" ? "shape.gh"
                                 : at == "below" ? "../shape.gh"
                                 : at == "above" ? "geo/shape.gh"
                                                 : "../app/geo/shape.gh"};
    loader.add(ROOT / path,
               fmt::format("import \"{}\" as s;\npub const f = fn(v: s.Shape, d: &dyn s.Seen): i32 "
                           "{{ _ = v; _ = d; {} }};\n",
                           shape,
                           use));
    const std::vector<std::pair<std::string, std::filesystem::path>> libraries{
        {"lib", ROOT / "lib/root.gh"}};
    return helpers::diagnostics_of(loader, ROOT / path, {.testing = true}, libraries);
}

} // namespace

TEST_CASE("`pub(mod)` reaches the module's folder, and `pub(package)` every file of the package") {
    const std::string_view at{GENERATE("sibling", "below", "above", "library")};
    CAPTURE(at);

    SECTION("pub(mod)") {
        const std::string_view use{GENERATE("return s.in_mod;",
                                            "return s.near.one;",
                                            "return v.a;",
                                            "return v.hidden();",
                                            "let made: s.Shape = .{ .a = 4 }; return made.c;",
                                            "let .{ .a = |x| } = v; return x;")};
        CAPTURE(use);
        const auto found{used_from(at, use)};
        if (at == "sibling" || at == "below") {
            helpers::check_errors<sema::diagnostic>(found.errors);
        } else {
            REQUIRE_FALSE(found.errors.empty());
            CHECK(found.errors[0].get_error() == sema::error::ILLEGAL_PRIVATE_ACCESS);
        }
    }

    SECTION("a `pub(mod)` interface method") {
        const auto found{used_from(at, "return d.seen() + d.shown();")};
        if (at == "sibling" || at == "below") {
            helpers::check_errors<sema::diagnostic>(found.errors);
        } else {
            REQUIRE(found.errors.size() == 1);
            CHECK(found.errors[0].get_error() == sema::error::SEALED_METHOD);
        }
    }

    SECTION("pub(package)") {
        const std::string_view use{
            GENERATE("return s.in_package;", "return v.b;", "return s.Shape.shared();")};
        CAPTURE(use);
        const auto found{used_from(at, use)};
        if (at == "library") {
            REQUIRE(found.errors.size() == 1);
            CHECK(found.errors[0].get_error() == sema::error::ILLEGAL_PRIVATE_ACCESS);
        } else {
            helpers::check_errors<sema::diagnostic>(found.errors);
        }
    }
}

TEST_CASE("Only a plain `pub` field reflects as public") {
    constexpr std::string_view use{
        "if comptime (@typeInfo(s.Shape).struct.fields[{}].is_pub) {{ return s.in_mod; }}"
        " return 0;"};
    helpers::check_errors<sema::diagnostic>(used_from("above", fmt::format(use, 0)).errors);
    helpers::check_errors<sema::diagnostic>(used_from("above", fmt::format(use, 1)).errors);
    CHECK_FALSE(used_from("above", fmt::format(use, 2)).errors.empty());
}

TEST_CASE("`pub(mod)` in a file no module holds is an error where it is written") {
    const std::string_view source{
        GENERATE("pub(mod) const x = 1;",
                 "const S = struct { pub(mod) x: i32 };",
                 "const S = struct { pub(mod) const x = 1; };",
                 "const I = interface { pub(mod) const x = fn(&self): void; };")};
    CAPTURE(source);
    CHECK(helpers::raised(source, sema::error::NO_ENCLOSING_MODULE));
}

TEST_CASE("The fix for a private name writes the narrowest level that reaches the use") {
    const auto fixed{[](std::string_view declared, std::string_view user) {
        mod::memory_loader loader;
        loader.add(ROOT / "app/geo/mod.gh", "");
        loader.add(ROOT / "app/geo/shape.gh", std::string{declared});
        loader.add(ROOT / "lib/root.gh", "");
        const std::filesystem::path path{user};
        const auto                  from{path.parent_path().generic_string()};
        const std::string_view      shape{from == "app/geo" ? "shape.gh"
                                          : from == "app"   ? "geo/shape.gh"
                                                            : "../app/geo/shape.gh"};
        loader.add(ROOT / path, fmt::format("import \"{}\" as s;\npub const y = s.x;\n", shape));
        const std::vector<std::pair<std::string, std::filesystem::path>> libraries{
            {"lib", ROOT / "lib/root.gh"}};
        const auto found{
            helpers::diagnostics_of(loader, ROOT / path, {.testing = true}, libraries)};
        REQUIRE_FALSE(found.errors.empty());
        const auto& fixes{found.errors[0].get_fixes()};
        REQUIRE(fixes.size() == 1);
        const auto& edit{fixes[0].edits[0]};
        std::string text{declared};
        return text.replace(edit.span.start.column,
                            edit.span.end.column - edit.span.start.column,
                            edit.replacement);
    }};
    CHECK(fixed("const x = 1;", "app/geo/a.gh") == "pub(mod) const x = 1;");
    CHECK(fixed("const x = 1;", "app/a.gh") == "pub(package) const x = 1;");
    CHECK(fixed("const x = 1;", "lib/a.gh") == "pub const x = 1;");
    CHECK(fixed("pub(mod) const x = 1;", "app/a.gh") == "pub(package) const x = 1;");
    CHECK(fixed("pub(package) const x = 1;", "lib/a.gh") == "pub const x = 1;");
}

} // namespace ghoti::tests
