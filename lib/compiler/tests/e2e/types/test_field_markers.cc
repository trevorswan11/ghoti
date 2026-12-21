#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Whether analyzing `src` reports an error of kind `code`
[[nodiscard]] auto reports(std::string_view src, sema::error code) -> bool {
    const auto found{helpers::analysis_diagnostics(src)};
    return std::ranges::any_of(found.errors,
                               [&](const sema::diagnostic& d) { return d.get_error() == code; });
}

} // namespace

TEST_CASE("`@typeInfo` lists a field's markers in written order") {
    CHECK(helpers::compile_and_run(R"(
        const Units = struct {};
        const Hidden = struct {};
        const Reading = struct {
            @[mark(Units), mark(Hidden)] value: i32,
            plain: i32,
        };
        const Event = union(enum) { @[mark(Hidden)] tick: void, value: i32 };

        pub const main = fn(): i32 {
            const fields = @typeInfo(Reading).@"struct".fields;
            if comptime (fields[0].markers.len != 2 or fields[1].markers.len != 0) return 1;
            if comptime (fields[0].markers[0] != Units or fields[0].markers[1] != Hidden) return 2;
            const variants = @typeInfo(Event).@"union".fields;
            if comptime (variants[0].markers.len != 1 or variants[0].markers[0] != Hidden) return 3;
            if comptime (variants[1].markers.len != 0) return 4;
            return 42;
        };
    )") == 42);
}

TEST_CASE("`@Struct` and `@Union` keep the markers `@typeInfo` reports") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = struct {};
        const Written = struct { @[mark(Tag)] a: i32, b: i32 };
        const Copied = @Struct(@typeInfo(Written).@"struct");
        const Choice = union(enum) { @[mark(Tag)] a: i32, b: i32 };
        const CopiedChoice = @Union(@typeInfo(Choice).@"union");

        pub const main = fn(): i32 {
            const fields = @typeInfo(Copied).@"struct".fields;
            if comptime (fields[0].markers.len != 1 or fields[0].markers[0] != Tag) return 1;
            if comptime (fields[1].markers.len != 0) return 2;
            const variants = @typeInfo(CopiedChoice).@"union".fields;
            if comptime (variants[0].markers.len != 1 or variants[0].markers[0] != Tag) return 3;
            return 42;
        };
    )") == 42);
}

TEST_CASE("A field marked `Skip` is left out of the derived comparisons") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const Entry = struct {
            key: i32,
            @[mark(builtin.Skip)] hits: u32,
        };

        pub const main = fn(): i32 {
            let a = Entry{ .key = 1, .hits = 10 };
            let b = Entry{ .key = 1, .hits = 99 };
            let c = Entry{ .key = 2, .hits = 0 };
            if (a != b or a.cmp(&b) != .eq) return 1;
            if (!(a < c) or c.min(a).key != 1) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("A skipped field needn't implement the derived interface") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const Sample = struct { at: u32, @[mark(builtin.Skip)] value: f64 };

        pub const main = fn(): i32 {
            let a = Sample{ .at = 1, .value = 0.5 };
            let b = Sample{ .at = 2, .value = 0.25 };
            return if (a < b and a == .{ .at = 1, .value = 7.0 }) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("A skipped union variant's payloads always compare equal") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const Slot = union(enum) { empty: void, @[mark(builtin.Skip)] cached: f64, held: i32 };

        pub const main = fn(): i32 {
            let a: Slot = .{ .cached = 1.0 };
            let b: Slot = .{ .cached = 2.0 };
            let h: Slot = .{ .held = 3 };
            if (a != b or a.cmp(&b) != .eq) return 1;
            if (!(a < h) or h == .{ .held = 4 }) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("An empty impl's defaults honor `Skip` like a derive") {
    CHECK(helpers::compile_and_run(R"(
        const Node = struct { id: i32, @[mark(builtin.Skip)] scratch: i32 };
        impl builtin.PartialEquatable for Node {}

        pub const main = fn(): i32 {
            let a = Node{ .id = 3, .scratch = 1 };
            return if (a == .{ .id = 3, .scratch = 2 }) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("`mark` applies only to fields and takes a type") {
    CHECK(reports(R"(
        @[mark(builtin.Skip)]
        const x = 5;
    )",
                  sema::error::ILLEGAL_ATTRIBUTE));
    CHECK(reports(R"(
        const P = struct { @[mark(5)] v: i32 };
        pub const main = fn(): i32 { let p = P{ .v = 1 }; return p.v; };
    )",
                  sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
