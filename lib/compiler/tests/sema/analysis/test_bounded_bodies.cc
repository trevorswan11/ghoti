#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

// The messages of a program, every declaration analyzed
[[nodiscard]] auto checked_messages(std::string_view source) -> std::vector<std::string> {
    const helpers::analysis_run run{source, {.check_all = true}};
    return run.messages();
}

} // namespace

TEST_CASE("a bounded body calling a method its bounds don't provide is reported (#808)") {
    // A call with a type that has `weight` compiles; the check catches what the bound doesn't say
    const auto run{helpers::analyze_rejected(R"(
        @[derive(builtin.Comparable)]
        const Crate = struct { kg: i32 };
        impl Crate { pub const weight = fn(&self): i32 { return self.kg; }; }
        const heaviest = fn(comptime T: type, items: []T): T where T: builtin.Comparable {
            let mut best = items[0];
            for (items) |x| {
                if (x.weight() > best.weight()) best = x;
            }
            return best;
        };
        pub const main = fn(): i32 {
            let crates = [_]Crate{ .{ .kg = 3 }, .{ .kg = 9 } };
            return heaviest(Crate, &crates).kg;
        };
    )")};
    CHECK(run.codes() ==
          std::vector{sema::error::BODY_EXCEEDS_BOUNDS, sema::error::BODY_EXCEEDS_BOUNDS});
    CHECK(run.messages().front() ==
          "'heaviest' calls `weight` on 'T', which its bounds don't provide");
}

TEST_CASE("a bounded body may use its bounds, what they require, and the operators they back") {
    helpers::expect_accepted(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Named = interface : Shape { pub const name = fn(&self): []u8; };
        const describe = fn(comptime T: type, a: T, b: T): i32 where T: builtin.Comparable, T: Named {
            let copy = a;
            if (copy == b or a < b or a.eq(&b) or a.cmp(&b) == .gt) return a.area();
            _ = a.name();
            return a.max(b).area();
        };
        const Sq = struct { s: i32 };
        impl builtin.PartialEquatable for Sq {}
        impl builtin.Equatable for Sq {}
        impl builtin.PartialComparable for Sq {}
        impl builtin.Comparable for Sq {}
        impl Shape for Sq { pub const area = fn(&self): i32 { return self.s * self.s; }; }
        impl Named for Sq { pub const name = fn(&self): []u8 { return "sq"; }; }
        pub const main = fn(): i32 { return describe(Sq, .{ .s = 2 }, .{ .s = 3 }); };
    )");
}

TEST_CASE("a bounded type has no fields and no operators its bounds don't back") {
    const auto messages{checked_messages(R"(
        const f = fn(comptime T: type, a: T, b: T): T where T: builtin.PartialEquatable {
            if (a < b) return b;
            _ = a.size;
            return a + b;
        };
    )")};
    REQUIRE(messages.size() == 3);
    CHECK(messages[0] ==
          "'f' uses `<` on 'T', which its bounds don't provide; `<` needs 'PartialComparable'");
    CHECK(messages[1] == "'f' reads `size` of 'T', but a bounded type's bounds give it no fields");
    CHECK(messages[2] == "'f' uses an operator on 'T' that no interface provides");
}

TEST_CASE("an uncalled bounded generic is still checked") {
    const auto messages{checked_messages(R"(
        const g = fn(comptime T: type, x: T): i32 where T: builtin.Equatable { return x.len(); };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() == "'g' calls `len` on 'T', which its bounds don't provide");
}

TEST_CASE("an unbounded generic stays duck-typed") {
    helpers::expect_accepted(R"(
        const Crate = struct { kg: i32 };
        impl Crate { pub const weight = fn(&self): i32 { return self.kg; }; }
        const weigh = fn(comptime T: type, x: T): i32 { return x.weight(); };
        pub const main = fn(): i32 { return weigh(Crate, .{ .kg = 4 }); };
    )");
}

TEST_CASE("what the check can't know isn't judged, and the rest still is (#809)") {
    // An unbounded type, a compile-time value and reflection on the bounded type
    const auto messages{checked_messages(R"(
        const mixed = fn(comptime T: type, comptime U: type, comptime n: usize, a: T, u: U): i32
        where T: builtin.PartialEquatable, (n > 0) {
            _ = u.anything();
            let buf: [n]u8 = undefined;
            _ = buf;
            if comptime (@typeInfo(T) == .int) {
                _ = a.inside_reflection();
            }
            if (a == a) {
                _ = a.missing();
            }
            return 0;
        };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() == "'mixed' calls `missing` on 'T', which its bounds don't provide");
}

TEST_CASE("a generic whose only type is unbounded isn't checked") {
    CHECK(checked_messages(R"(
        const just_value = fn(comptime T: type, comptime n: usize, x: T): i32 where (n > 0) {
            return x.anything();
        };
    )")
              .empty());
}

TEST_CASE("passing a bounded type on checks the callee's bounds against the caller's (#810)") {
    const auto messages{checked_messages(R"(
        const smallest = fn(comptime T: type, items: []T): T where T: builtin.PartialComparable {
            return items[0];
        };
        const caller = fn(comptime T: type, items: []T): T where T: builtin.PartialEquatable {
            return smallest(T, items);
        };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() ==
          "'caller' passes 'T' to 'smallest', which requires 'T: PartialComparable'");
}

TEST_CASE("bounds a caller's bounds imply pass, and a callee's body isn't checked for it") {
    CHECK(checked_messages(R"(
        const smallest = fn(comptime T: type, items: []T): T where T: builtin.PartialComparable {
            return items[0];
        };
        const loose = fn(comptime T: type, x: T): i32 { return x.anything(); };
        const caller = fn(comptime T: type, items: []T): bool where T: builtin.Comparable {
            const low = smallest(T, items);
            _ = loose(T, low);
            let maybe: builtin.Option(T) = .of(low);
            return maybe.is_some() and low == items[0];
        };
    )")
              .empty());
}

TEST_CASE("an omitted default argument's bounds are checked at the call") {
    const auto messages{checked_messages(R"(
        const asc = fn(comptime T: type): fn(lhs: &T, rhs: &T): bool where T: builtin.PartialComparable {
            return fn(lhs: &T, rhs: &T): bool { return *lhs < *rhs; };
        };
        const sorts = fn(comptime T: type, items: []mut T, less: impl Fn(lhs: &T, rhs: &T): bool = asc(T)): void {
            _ = items;
            _ = less;
        };
        const caller = fn(comptime T: type, items: []mut T): void where T: builtin.PartialEquatable {
            sorts(T, items);
        };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() ==
          "'caller' passes 'T' to 'asc', which requires 'T: PartialComparable', "
          "through the default arguments of 'sorts'");
}

TEST_CASE("an auto parameter's type and an impl parameter's are bounded too (#811)") {
    const auto messages{checked_messages(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const total = fn(a: auto, b: @TypeOf(a)): i32 where @TypeOf(a): Shape {
            return a.area() + b.perimeter();
        };
        const one = fn(s: impl Shape): i32 { return s.area() + s.sides(); };
    )")};
    REQUIRE(messages.size() == 2);
    CHECK(messages[0] ==
          "'total' calls `perimeter` on '@TypeOf(a)', which its bounds don't provide");
    CHECK(messages[1] == "'one' calls `sides` on '@TypeOf(s)', which its bounds don't provide");
}

TEST_CASE("a where item on a type built from a bounded one is a fact the check uses") {
    const auto messages{checked_messages(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const same = fn(comptime T: type, xs: []T, ys: []T): bool
        where T: Shape, []T: builtin.PartialEquatable {
            if (xs == ys) return true;
            return xs[0] == ys[0];
        };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() == "'same' uses `==` on 'T', which its bounds don't provide; `==` needs "
                              "'PartialEquatable'");
}

TEST_CASE("a parameterized impl's methods are checked against its where clause (#812)") {
    const auto messages{checked_messages(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { item: T }; };
        impl(T: type) Shape for Box(T) where T: Shape {
            pub const area = fn(&self): i32 { return self.item.area() + self.item.volume(); };
        }
        impl(T: type) builtin.PartialEquatable for Box(T) where T: builtin.PartialEquatable {
            pub const eq = fn(&self, other: &Box(T)): bool { return self.item == other.item; };
        }
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() ==
          "'impl Shape for Box(T)' calls `volume` on 'T', which its bounds don't provide");
}

TEST_CASE("an impl over a bounded type constructor meets its bound through its own clause") {
    CHECK(checked_messages(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Size = interface { pub const size = fn(&self): i32; };
        const Box = fn(comptime T: type): type where T: Show { return struct { item: T }; };
        impl(T: type) Size for Box(T) where T: Show {
            pub const size = fn(&self): i32 { return self.item.show(); };
        }
        impl(T: type) Show for Box(T) where T: Show {
            pub const show = fn(&self): i32 { return self.item.show() + 1; };
        }
    )")
              .empty());

    // Without the clause the impl passes an unbounded `T` on, which the ctor rejects
    const auto messages{checked_messages(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Size = interface { pub const size = fn(&self): i32; };
        const Box = fn(comptime T: type): type where T: Show { return struct { item: T }; };
        impl(T: type) Size for Box(T) { pub const size = fn(&self): i32 { return 0; }; }
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() == "'impl' passes 'T' to 'Box', which requires 'T: Show'");
}

TEST_CASE("an impl a program uses is checked as well") {
    const auto run{helpers::analyze_rejected(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { item: T }; };
        impl(T: type) Shape for Box(T) where T: Shape {
            pub const area = fn(&self): i32 { return self.item.area() * self.item.scale(); };
        }
        const Sq = struct { s: i32 };
        impl Shape for Sq { pub const area = fn(&self): i32 { return self.s * self.s; }; }
        impl Sq { pub const scale = fn(&self): i32 { return 2; }; }
        pub const main = fn(): i32 {
            let b = Box(Sq){ .item = .{ .s = 3 } };
            return b.area();
        };
    )")};
    CHECK(run.codes() == std::vector{sema::error::BODY_EXCEEDS_BOUNDS});
}

TEST_CASE("a bounded type constructor's struct methods are checked (#813)") {
    const auto messages{checked_messages(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Stack = fn(comptime T: type): type where T: Shape {
            return struct {
                items: [4]T,
                len: usize,
                pub const total = fn(&self): i32 {
                    let mut sum: i32 = 0;
                    for (self.items[0..self.len]) |it| {
                        sum += it.area() + it.weight();
                    }
                    return sum;
                };
                pub const top = fn(&self): T { return self.items[self.len - 1]; };
            };
        };
    )")};
    REQUIRE(messages.size() == 1);
    CHECK(messages.front() == "'Stack' calls `weight` on 'T', which its bounds don't provide");
}

} // namespace ghoti::tests
