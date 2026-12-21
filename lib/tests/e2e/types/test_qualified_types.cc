#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto any_contains(const std::vector<std::string>& messages, std::string_view text)
    -> bool {
    return std::ranges::any_of(messages, [&](const std::string& m) { return m.contains(text); });
}

} // namespace

TEST_CASE("a value read from a mutable place has its plain type (#802)") {
    CHECK(helpers::compile_and_run(R"(
        const V = struct { a: u32 };
        const B = fn(comptime T: type): type { return struct { v: T }; };
        const U = union(enum) { n: i32, f: bool };
        pub const main = fn(): i32 {
            let mut ints = [_]i32{ 1 };
            let mut structs = [_]V{ .{ .a = 1 } };
            let mut boxes = [_]B(i32){ .{ .v = 2 } };
            let mut unions = [_]U{ .{ .n = 3 } };
            let i = ints[0];
            let v = structs[0];
            let b = boxes[0];
            let u = unions[0];
            let through = &structs[0];
            if comptime (@TypeOf(i) != i32 or @TypeOf(ints[0]) != i32) return 1;
            if comptime (@TypeOf(v) != V or @TypeOf(*through) != V) return 2;
            if comptime (@TypeOf(b) != B(i32)) return 3;
            if comptime (@TypeOf(u) != U) return 4;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a volatile place's value is plain too") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut slot: u32 = 7;
            let p: ^mut volatile u32 = ^mut slot;
            let read = *p;
            if comptime (@TypeOf(read) != u32) return 1;
            return @intCast(read);
        };
    )") == 7);
}

TEST_CASE("diagnostics name a mutable copy of a type by the type's name") {
    const auto messages{helpers::analyze_rejected(R"(
        const V = struct { a: u32 };
        const B = fn(comptime T: type): type { return struct { v: T }; };
        pub const main = fn(): i32 {
            let mut boxes = [_]B(i32){ .{ .v = 2 } };
            let mut structs = [_]V{ .{ .a = 1 } };
            let x: i32 = &mut boxes[0];
            let y: i32 = structs;
            let p: ^mut volatile V = @ptrFromInt(^mut volatile V, 0x1000);
            let z: i32 = p;
            return x + y + z;
        };
    )")
                            .messages()};
    for (const std::string_view name : {"'B(i32)'", "'[1]V'", "'^mut volatile V'"}) {
        INFO(name);
        CHECK(any_contains(messages, name));
    }
    CHECK_FALSE(any_contains(messages, "'struct'"));
}

} // namespace ghoti::tests
