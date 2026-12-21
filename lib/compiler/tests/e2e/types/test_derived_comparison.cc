#include <algorithm>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Whether analyzing `src` reports an error whose message contains `text`
[[nodiscard]] auto reports(std::string_view                       src,
                           sema::error                            code,
                           std::string_view                       text,
                           const std::vector<helpers::mock_file>& imports = {}) -> bool {
    const auto found{helpers::analysis_diagnostics(src, imports)};
    return std::ranges::any_of(found.errors, [&](const sema::diagnostic& d) {
        return d.get_error() == code && d.get_message() && d.get_message()->contains(text);
    });
}

} // namespace

TEST_CASE("an empty impl derives a struct's comparisons field by field") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        impl builtin.PartialEquatable for Point {}
        impl builtin.Equatable for Point {}
        impl builtin.PartialComparable for Point {}
        impl builtin.Comparable for Point {}

        const Line = struct { from: Point, to: Point, label: []u8 };
        impl builtin.PartialEquatable for Line {}
        impl builtin.PartialComparable for Line {}

        pub const main = fn(): i32 {
            let a = Point{ .x = 1, .y = 2 };
            let b = Point{ .x = 1, .y = 3 };
            if (a != .{ .x = 1, .y = 2 } or a == b or !(a < b) or b.max(a) != b) return 1;
            let l1 = Line{ .from = a, .to = b, .label = "ab" };
            let l2 = Line{ .from = a, .to = b, .label = "ac" };
            if (l1 == l2 or !(l1 < l2) or l1 != l1) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("an empty impl derives a tagged union's comparisons by tag, then payload") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = union(enum) { dot: i32, circle: f32, empty: void };
        impl builtin.PartialEquatable for Shape {}
        impl builtin.PartialComparable for Shape {}

        pub const main = fn(): i32 {
            let d: Shape = .{ .dot = 3 };
            let d2: Shape = .{ .dot = 4 };
            let c: Shape = .{ .circle = 2.5 };
            let e: Shape = .{ .empty = {} };
            if (d != d or d == d2 or !(d < d2) or !(d < c) or !(c < e) or e != e) return 1;

            let zero: f32 = 0.0;
            let nan: Shape = .{ .circle = zero / zero };
            if (nan == nan or nan < nan or nan >= nan) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("derived comparisons fold at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        impl builtin.PartialEquatable for Point {}
        impl builtin.Equatable for Point {}
        impl builtin.PartialComparable for Point {}
        impl builtin.Comparable for Point {}
        const greater = Point{ .x = 0, .y = 1 } > Point{ .x = 0, .y = 0 };
        pub const main = fn(): i32 { return if (greater) 42 else 1; };
    )") == 42);
}

TEST_CASE("a field the default can't compare is reported by name") {
    CHECK(reports(R"(
        const Opaque = struct { v: i32 };
        const Holder = struct { id: i32, inner: Opaque };
        impl builtin.PartialEquatable for Holder {}
        pub const main = fn(): i32 {
            let h = Holder{ .id = 1, .inner = .{ .v = 2 } };
            return if (h == h) 0 else 1;
        };
    )",
                  sema::error::COMPILE_ERROR_REACHED,
                  "Holder.inner is a 'Opaque', which `eq` can't compare; write `eq` yourself"));
}

TEST_CASE("a float field can't take the default total order") {
    CHECK(reports(R"(
        const Sample = struct { at: u32, value: f64 };
        impl builtin.PartialEquatable for Sample {}
        impl builtin.Equatable for Sample {}
        impl builtin.PartialComparable for Sample {}
        impl builtin.Comparable for Sample {}
        pub const main = fn(): i32 {
            let s = Sample{ .at = 1, .value = 2.0 };
            return if (s < s) 0 else 1;
        };
    )",
                  sema::error::COMPILE_ERROR_REACHED,
                  "Sample.value is a 'f64', which `cmp` can't compare"));
}

TEST_CASE("an untagged union can't take the default comparisons") {
    CHECK(reports(R"(
        const Bits = union(void) { i: i32, f: f32 };
        impl builtin.PartialEquatable for Bits {}
        pub const main = fn(): i32 {
            let b: Bits = .{ .i = 1 };
            return if (b == b) 0 else 1;
        };
    )",
                  sema::error::COMPILE_ERROR_REACHED,
                  "Bits is an untagged union"));
}

TEST_CASE("a default reads private fields only for an impl in the type's own module") {
    // The impl lives in the interface's module, so its default can't see `Secret`'s fields
    CHECK(reports(R"(
        import "other.gh" as other;
        const Peek = interface {
            pub const peek = fn(&self): i32 {
                unroll for (@typeInfo(@This()).@"struct".fields) |field| {
                    return @field(self, field.name);
                }
                return 0;
            };
        };
        impl Peek for other.Secret {}
        pub const main = fn(): i32 { return (other.Secret.make()).peek(); };
    )",
                  sema::error::ILLEGAL_PRIVATE_ACCESS,
                  "Field 'hidden' of",
                  {helpers::mock_file{.path = "other.gh", .source = R"(
        pub const Secret = struct {
            hidden: i32,
            pub const make = fn(): Secret { return .{ .hidden = 7 }; };
        };
    )"}}));
}

} // namespace ghoti::tests
