#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

struct tag_case {
    usize variants;
    usize tag_bytes;
};

// `const U = union(enum) { v0: void, ... }` with `variants` empty variants and then `extra`
[[nodiscard]] auto wide_union(usize variants, std::string_view extra = {}) -> std::string {
    std::string source{"const U = union(enum) {"};
    for (usize i{0}; i < variants; ++i) { source += fmt::format(" v{}: void,", i); }
    source += fmt::format(" {} }};\n", extra);
    return source;
}

} // namespace

TEST_CASE("A tagged union's tag is the smallest unsigned integer that holds its variant count") {
    const auto c{GENERATE(
        tag_case{1, 1}, tag_case{2, 1}, tag_case{255, 1}, tag_case{256, 1}, tag_case{257, 2})};
    CAPTURE(c.variants);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        {0}
        pub const main = fn(): i32 {{
            if (@sizeOf(U) != {1} or @alignOf(U) != {1}) {{ return 1; }}
            let last: U = .v{2};
            if (last != .v{2}) {{ return 2; }}
            if (last == .v0 and {2} != 0) {{ return 3; }}
            return 0;
        }};
    )",
                                               wide_union(c.variants),
                                               c.tag_bytes,
                                               c.variants - 1)) == 0);
}

TEST_CASE("A tagged union's payload follows its tag at the payload's alignment") {
    CHECK(helpers::compile_and_run(R"(
        const Byte = union(enum) { some: u8, none: void };
        const Word = union(enum) { a: u32, b: u8, c: void };
        const Wide = union(enum) { a: u64, b: void };
        pub const main = fn(): i32 {
            if (@sizeOf(Byte) != 2 or @alignOf(Byte) != 1) { return 1; }
            if (@sizeOf(Word) != 8 or @alignOf(Word) != 4) { return 2; }
            if (@sizeOf(Wide) != 16 or @alignOf(Wide) != 8) { return 3; }
            let w: Word = .{ .a = 0xdead_beef };
            let b: Word = .{ .b = 7 };
            return match (w) {
                .a(|v|) => if (v == 0xdead_beef and b.b == 7) 0 else 4,
                .b => 5,
                .c => 6,
            };
        };
    )") == 0);
}

TEST_CASE("A payload past the 256th variant is reached through a two-byte tag") {
    CHECK(helpers::compile_and_run(wide_union(256, "last: u32") + R"(
        const make = fn(x: u32): U { return .{ .last = x }; };
        pub const main = fn(): i32 {
            if (@sizeOf(U) != 8) { return 1; }
            let u = make(41);
            if (u != .last) { return 2; }
            return @intCast(u.last + 1);
        };
    )") == 42);
}

TEST_CASE("`union(E)` keeps its tag in `E`'s backing integer") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum : u16 { a, b };
        const U = union(E) { a: u8, b: void };
        const Small = enum : u8 { x = 5, y = 9 };
        const V = union(Small) { x: u32, y: void };
        pub const main = fn(): i32 {
            if (@sizeOf(U) != 4 or @alignOf(U) != 2) { return 1; }
            if (@sizeOf(V) != 8 or @alignOf(V) != 4) { return 2; }
            let v: V = .y;
            let u: U = .{ .a = 3 };
            if (v != .y) { return 3; }
            return match (u) {
                .a(|x|) => @intCast(x),
                .b => 4,
            };
        };
    )") == 3);
}

TEST_CASE("A tagged union whose payloads all take no space is its tag") {
    CHECK(helpers::compile_and_run(R"(
        const Unit = struct {};
        const U = union(enum) { a: Unit, b: Unit };
        const KNOWN: U = .{ .b = .{} };
        const which = fn(u: U): i32 { return match (u) { .a => 4, .b => 2 }; };
        pub const main = fn(): i32 {
            let mut u: U = .{ .a = .{} };
            let first = which(u);
            u = KNOWN;
            return first * 10 + which(u);
        };
    )") == 42);
}

} // namespace ghoti::tests
