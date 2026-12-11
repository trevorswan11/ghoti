#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/arena.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/sema/error.hh"
#include "compiler/syntax/parser.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/formatter.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`.|name|` binds a field to a name of its own") {
    SECTION("in a local declaration, beside the long form") {
        CHECK(helpers::compile_and_run(R"(
            const O = union(enum) { some: i32, none: void };
            const P = struct { pub size: i32, pub ctrl: O, pub skip: i32 };
            pub const main = fn(): i32 {
                let p = P{ .size = 3, .ctrl = .{ .some = 4 }, .skip = 0 };
                let .{ .|size|, .ctrl = .some(|c|) } = p else return 1;
                return size * 10 + c;
            };
        )") == 34);
    }

    SECTION("folded at compile time") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub x: i32, pub y: i32 };
            const .{ .|x|, .|y| } = P{ .x = 5, .y = 6 };
            pub const main = fn(): i32 {
                return x * y;
            };
        )") == 30);
    }

    SECTION("in a loop capture") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub x: i32, pub y: i32 };
            pub const main = fn(): i32 {
                let ps = [2]P{ .{ .x = 1, .y = 2 }, .{ .x = 3, .y = 4 } };
                let mut sum: i32 = 0;
                for (ps) |.{ .|x|, .|y| }| {
                    sum += x * y;
                }
                return sum;
            };
        )") == 14);
    }

    SECTION("in a match arm") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub x: i32, pub y: i32 };
            const S = union(enum) { at: P, gone: void };
            const f = fn(s: S): i32 {
                return match (s) {
                    .at(.{ .x = 0, .|y| }) => y,
                    .at(.{ .|x| }) => x * 100,
                    .gone => -1,
                };
            };
            pub const main = fn(): i32 {
                return f(.{ .at = .{ .x = 0, .y = 7 } }) + f(.{ .at = .{ .x = 2, .y = 0 } });
            };
        )") == 207);
    }

    SECTION("with a modifier that writes through") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub x: i32, pub y: i32 };
            pub const main = fn(): i32 {
                let mut p = P{ .x = 1, .y = 2 };
                let .{ .|&mut x|, .|y| } = p;
                x = 40;
                return p.x + y;
            };
        )") == 42);
    }

    SECTION("with a raw name") {
        CHECK(helpers::compile_and_run(R"(
            const P = struct { pub @"type": i32 };
            pub const main = fn(): i32 {
                let .{ .|@"type"| } = P{ .@"type" = 9 };
                return @"type";
            };
        )") == 9);
    }
}

TEST_CASE("`.|name|` is rejected where it can't name a field") {
    constexpr std::string_view SHAPES{R"(
        const P = struct { pub x: i32, y: i32 };
        const p = P{ .x = 0, .y = 0 };
    )"};
    const auto                 rejects{[&](std::string_view body, sema::error code) {
        return helpers::raised(
            fmt::format("{}\npub const main = fn(): i32 {{ {} }};", SHAPES, body), code);
    }};
    CHECK(rejects("let .{ .|x|, .x = |again| } = p; return x + again;",
                  sema::error::DUPLICATE_FIELD));
    CHECK(rejects("let .{ .|z| } = p; return z;", sema::error::UNKNOWN_FIELD));
    CHECK(
        rejects("let .{ .|_x| } = [2]i32{ 1, 2 }; return _x;", sema::error::ILLEGAL_MATCH_PATTERN));

    // A private field is private to its module
    const auto other{helpers::make_vector<helpers::mock_file>(
        helpers::mock_file{"other.gh",
                           "pub const T = struct { hidden: i32 };\n"
                           "pub const make = fn(): T { return .{ .hidden = 1 }; };\n",
                           "other"})};
    CHECK(helpers::raised("import other;\npub const main = fn(): i32 {\n"
                          "    let .{ .|hidden| } = other.make();\n"
                          "    return hidden;\n"
                          "};\n",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          other));

    // `.|_|` names no field
    syntax::parser parser{"let .{ .|_| } = p;"};
    parser.enable_default_wrappers();
    ghoti::arena arena;
    ast::AST     ast;
    CHECK_FALSE(parser.consume(ast, arena).empty());
}

TEST_CASE("`.|name|` formats as written") {
    helpers::round_trips("const f = fn(): void {\n    let .{ .|size|, .ctrl = |c| } = self;\n};");
    helpers::round_trips("const f = fn(): void {\n    let .{ .|&mut x|, .|@\"type\"| } = p;\n};");
    helpers::round_trips("const f = fn(): void {\n    for (ps) |.{ .|x| }| {}\n};");
    // The long form keeps its spelling
    helpers::round_trips("const f = fn(): void {\n    let .{ .x = |x| } = p;\n};");
}

} // namespace ghoti::tests
