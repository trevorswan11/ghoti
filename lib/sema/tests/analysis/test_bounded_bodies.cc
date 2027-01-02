#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The lines a program's bodies go past their bounds on, every declaration analyzed
[[nodiscard]] auto exceeded_lines(std::string_view source) -> std::vector<usize> {
    const helpers::analysis_run run{source, {.check_all = true}};
    std::vector<usize>          lines;
    for (const auto& d : run.out().diagnostics) {
        CHECK(d.get_error() == sema::error::BODY_EXCEEDS_BOUNDS);
        lines.emplace_back(UNWRAP(d.location()).line);
    }
    return lines;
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
    CHECK(run.codes().front() == sema::error::BODY_EXCEEDS_BOUNDS);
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
    // The `<`, the field read and the `+`, each on its own line
    CHECK(exceeded_lines(R"(
        const f = fn(comptime T: type, a: T, b: T): T where T: builtin.PartialEquatable {
            if (a < b) return b;
            _ = a.size;
            return a + b;
        };
    )") == std::vector<usize>{2, 3, 4});
}

TEST_CASE("an uncalled bounded generic is still checked") {
    CHECK(exceeded_lines(R"(
        const g = fn(comptime T: type, x: T): i32 where T: builtin.Equatable { return x.len(); };
    )") == std::vector<usize>{1});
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
    const auto lines{exceeded_lines(R"(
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
    // Only the call in the bounded branch, `a.missing()`
    CHECK(lines == std::vector<usize>{10});
}

TEST_CASE("a generic whose only type is unbounded isn't checked") {
    CHECK(exceeded_lines(R"(
        const just_value = fn(comptime T: type, comptime n: usize, x: T): i32 where (n > 0) {
            return x.anything();
        };
    )")
              .empty());
}

TEST_CASE("passing a bounded type on checks the callee's bounds against the caller's (#810)") {
    const auto lines{exceeded_lines(R"(
        const smallest = fn(comptime T: type, items: []T): &T where T: builtin.PartialComparable {
            return &items[0];
        };
        const caller = fn(comptime T: type, items: []T): &T where T: builtin.PartialEquatable {
            return smallest(T, items);
        };
    )")};
    // The call passing `T` on
    CHECK(lines == std::vector<usize>{5});
}

TEST_CASE("passing a bounded value to an `impl` parameter checks that bound too") {
    const auto lines{exceeded_lines(R"(
        const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
        const Show = interface { pub const show = fn(&self): i32 { return 1; }; };
        const by_ref = fn(x: &impl Send): i32 { return x.send(); };
        const by_value = fn(x: impl Send): i32 { return x.send(); };
        const borrows = fn(comptime T: type, x: &T): i32 where T: Show { return by_ref(x); };
        const copies = fn(comptime T: type, x: T): i32 where T: Show { return by_value(x); };
        const allowed = fn(comptime T: type, x: &T): i32 where T: Send { return by_ref(x); };
    )")};
    // The arguments of `borrows` and `copies`, whose `T` has no `Send`
    CHECK(lines == std::vector<usize>{5, 6});
}

TEST_CASE("bounds a caller's bounds imply pass, and a callee's body isn't checked for it") {
    CHECK(exceeded_lines(R"(
        const smallest = fn(comptime T: type, items: []T): T
            where T: builtin.PartialComparable + builtin.Copy {
            return items[0];
        };
        const loose = fn(comptime T: type, x: T): i32 { return x.anything(); };
        const caller = fn(comptime T: type, items: []T): bool
            where T: builtin.Comparable + builtin.Copy {
            const low = smallest(T, items);
            _ = loose(T, low);
            let maybe: builtin.Option(T) = .of(low);
            return maybe.is_some() and low == items[0];
        };
    )")
              .empty());
}

TEST_CASE("an omitted default argument's bounds are checked at the call") {
    const auto lines{exceeded_lines(R"(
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
    // The call that leaves `sorts`'s default off
    CHECK(lines == std::vector<usize>{9});
}

TEST_CASE("an auto parameter's type and an impl parameter's are bounded too (#811)") {
    const auto lines{exceeded_lines(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const total = fn(a: auto, b: @TypeOf(a)): i32 where @TypeOf(a): Shape {
            return a.area() + b.perimeter();
        };
        const one = fn(s: impl Shape): i32 { return s.area() + s.sides(); };
    )")};
    // `b.perimeter()` and `s.sides()`
    CHECK(lines == std::vector<usize>{3, 5});
}

TEST_CASE("an impl Fn bound may name what an earlier parameter's bound gives") {
    const auto lines{exceeded_lines(R"(
        const Shape = interface { Unit: type; pub const area = fn(&self): i32; };
        const UnitOf = fn(comptime S: type): type where S: Shape { return S.Unit; };
        const by_impl = fn(s: impl Shape, f: impl Fn(x: UnitOf(@TypeOf(s))): auto): i32 {
            return s.area();
        };
        const by_where = fn(comptime S: type, s: S, f: impl Fn(x: UnitOf(S)): auto): i32
        where S: Shape {
            return s.area();
        };
    )")};
    // `UnitOf` sees each bound, whether `impl` or `where` gives it
    CHECK(lines.empty());
}

TEST_CASE("a where item on a type built from a bounded one is a fact the check uses") {
    const auto lines{exceeded_lines(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const same = fn(comptime T: type, xs: []T, ys: []T): bool
        where T: Shape, []T: builtin.PartialEquatable {
            if (xs == ys) return true;
            return xs[0] == ys[0];
        };
    )")};
    // Only the element comparison, since the slices' is a fact the clause states
    CHECK(lines == std::vector<usize>{5});
}

TEST_CASE("a parameterized impl's methods are checked against its where clause (#812)") {
    const auto lines{exceeded_lines(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { item: T }; };
        impl(T: type) Shape for Box(T) where T: Shape {
            pub const area = fn(&self): i32 { return self.item.area() + self.item.volume(); };
        }
        impl(T: type) builtin.PartialEquatable for Box(T) where T: builtin.PartialEquatable {
            pub const eq = fn(&self, other: &Box(T)): bool { return self.item == other.item; };
        }
    )")};
    // `self.item.volume()`
    CHECK(lines == std::vector<usize>{4});
}

TEST_CASE("an impl over a bounded type constructor meets its bound through its own clause") {
    CHECK(exceeded_lines(R"(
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
    const auto lines{exceeded_lines(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Size = interface { pub const size = fn(&self): i32; };
        const Box = fn(comptime T: type): type where T: Show { return struct { item: T }; };
        impl(T: type) Size for Box(T) { pub const size = fn(&self): i32 { return 0; }; }
    )")};
    CHECK(lines == std::vector<usize>{4});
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
    const auto lines{exceeded_lines(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Stack = fn(comptime T: type): type where T: Shape {
            return struct {
                items: [4]T,
                len: usize,
                pub const total = fn(&self): i32 {
                    let mut sum: i32 = 0;
                    for (self.items[0..self.len]) |&it| {
                        sum += it.area() + it.weight();
                    }
                    return sum;
                };
                pub const top = fn(&self): &T { return &self.items[self.len - 1]; };
            };
        };
    )")};
    // `it.weight()`
    CHECK(lines == std::vector<usize>{9});
}

TEST_CASE("an impl over an array of any length is checked") {
    const auto lines{exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        impl(T: type, n: usize) Sized for [n]T where T: Sized {
            pub const area = fn(&self): i32 {
                let mut sum: i32 = 0;
                for (*self) |item| { sum += item.area(); }
                for (*self) |item| { sum += item.missing(); }
                for (self[..], 0..) |&item, i| { sum += item.missing(); }
                for (0..self.len) |i| { sum += self[i].missing(); }
                sum += self[0].missing();
                return sum;
            };
        }
    )")};
    CHECK(lines == std::vector<usize>{6, 7, 8, 9});
}

TEST_CASE("a generic method of a generic impl or type is held to its type's bounds and its own") {
    const auto lines{exceeded_lines(R"(
        const Sink = interface { pub const put = fn(&mut self, x: i32): void; };
        const Sized = interface { pub const area = fn(&self): i32; };
        const Named = interface { pub const name = fn(&self): i32; };
        const Sends = interface { pub const send = fn(&self, out: &mut impl Sink): void; };
        impl(T: type) Sends for []T where T: Sized {
            pub const send = fn(&self, out: &mut impl Sink): void {
                out.put(self[0].area());
                out.put(self[0].missing());
                out.flush();
            };
        }
        const Box = fn(comptime T: type): type where T: Sized {
            return struct {
                x: T,
                pub const named = fn(&self, out: &auto): i32 where T: Named { return self.x.name(); };
                pub const plain = fn(&self, out: &auto): i32 { return self.x.name(); };
                pub const sized = fn(&self, out: &auto): i32 { return self.x.area(); };
            };
        };
    )")};
    CHECK(lines == std::vector<usize>{16, 8, 9});
}

TEST_CASE("a bound on what a parameter refers to is checked") {
    const auto lines{exceeded_lines(R"(
        const Sink = interface { pub const put = fn(&mut self, x: i32): void; };
        const send = fn(out: &mut impl Sink, all: []impl Sink): void {
            out.put(1);
            out.flush();
            all[0].flush();
        };
    )")};
    CHECK(lines == std::vector<usize>{4, 5});
}

TEST_CASE("a generic function over an array of any length is checked") {
    const auto lines{exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const first = fn(comptime T: type, comptime m: usize, xs: [m]T): T where T: Sized {
            return xs[0];
        };
        const total = fn(comptime T: type, comptime n: usize, xs: [n]T): i32 where T: Sized {
            let copy: [n]T = xs;
            let longer: [n + 1]T = undefined;
            let same: [n]T = if (copy[0].area() == 0) xs else copy;
            return first(T, n, same).area() + longer[0].area() + same[1].missing();
        };
    )")};
    CHECK(lines == std::vector<usize>{9});
}

TEST_CASE("a type constructor over an array of any length has its methods checked") {
    const auto lines{exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const Buffer = fn(comptime T: type, comptime n: usize): type where T: Sized {
            return struct {
                items: [n]T,
                pub const first = fn(&self): i32 { return self.items[0].area(); };
                pub const second = fn(&self): i32 { return self.items[1].missing(); };
            };
        };
    )")};
    CHECK(lines == std::vector<usize>{6});
}

TEST_CASE("a branch on an unknown length is judged in neither arm, and the rest still is") {
    const auto branch{GENERATE(values<std::string_view>({
        "if comptime (n == 0) { sum += xs[0].missing(); } else { sum += xs[1].missing(); }",
        "if comptime (n + 1 > 4 and !(n == 2)) { sum += xs[0].missing(); }",
        "if comptime (n > 2 or xs[0].missing() == 1) { sum += 1; }",
        "if comptime (@sizeOf([n]T) > 8) { sum += xs[0].missing(); }",
        "if comptime (@sizeOf(T) == 0) { sum += xs[0].missing(); }",
        "if comptime (@typeInfo(T) == .int) { sum += xs[0].missing(); }",
        "if comptime (@typeInfo(T) != .int) { sum += xs[0].missing(); }",
        "match comptime (n) { 0 => { sum += 1; }, _ => { sum += xs[0].missing(); } }",
        "unroll for (0..n) |i| { sum += xs[i].missing(); }",
    }))};
    CAPTURE(branch);
    const auto lines{exceeded_lines(fmt::format(R"(
        const Sized = interface {{ pub const area = fn(&self): i32; }};
        const total = fn(comptime T: type, comptime n: usize, xs: [n]T): i32 where T: Sized {{
            let mut sum: i32 = 0;
            {}
            return sum + xs[0].missing();
        }};
    )",
                                                branch))};
    CHECK(lines == std::vector<usize>{5});
}

TEST_CASE("a bound on an array of any length is met by an impl over every length") {
    const auto lines{exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const Named = interface { pub const name = fn(&self): i32; };
        impl(T: type, k: usize) Sized for [k]T where T: Sized {
            pub const area = fn(&self): i32 { return self[0].area(); };
        }
        impl Named for [4]u8 { pub const name = fn(&self): i32 { return 1; }; }
        const sized = fn(comptime T: type, x: T): i32 where T: Sized { return x.area(); };
        const named = fn(comptime T: type, x: T): i32 where T: Named { return x.name(); };
        const total = fn(comptime T: type, comptime n: usize, xs: [n]T): i32 where T: Sized {
            return sized([n]T, xs) + xs.area() + named([n]T, xs);
        };
    )")};
    CHECK(lines == std::vector<usize>{10});
}

TEST_CASE("a compile-time branch on an undefined bool is reported") {
    const auto branch{GENERATE(values<std::string_view>({
        "if comptime (b) { return 1; }",
        "match comptime (1) { 1 if b => { return 1; }, _ => {} }",
    }))};
    CAPTURE(branch);
    const helpers::analysis_run run{fmt::format(
        "const b: bool = undefined;\npub const main = fn(): i32 {{ {} return 0; }};", branch)};
    REQUIRE_FALSE(run.out().diagnostics.empty());
    CHECK(run.out().diagnostics.begin()->get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
}

TEST_CASE("a generic method of a plain impl or type is held to its own bounds") {
    auto lines{exceeded_lines(R"(
        const Sink = interface { pub const put = fn(&mut self, x: i32): void; };
        const Sends = interface {
            pub const send = fn(&self, out: &mut impl Sink): void;
            pub const twice = fn(&self, out: &mut impl Sink): void { out.again(); };
        };
        const Pair = struct {
            a: i32,
            pub const each = fn(&self, out: &mut impl Sink): void { out.put(self.a); out.flush(); };
            pub const Inner = struct {
                b: i32,
                pub const one = fn(&self, out: &mut impl Sink): void { out.stop(); };
            };
        };
        impl Sends for Pair {
            pub const send = fn(&self, out: &mut impl Sink): void { out.close(); };
        }
        impl Sends for i32 {
            pub const send = fn(&self, out: &mut impl Sink): void { out.put(*self); };
        }
    )")};
    // The default both impls take is reported once
    std::ranges::sort(lines);
    CHECK(lines == std::vector<usize>{4, 8, 11, 15});
}

TEST_CASE("a duck-typed type constructor's methods with bounds are held to those alone") {
    CHECK(exceeded_lines(R"(
        const Sink = interface { pub const put = fn(&mut self, x: i32): void; };
        const Box = fn(comptime T: type): type {
            return struct {
                x: T,
                pub const plain = fn(&self): i32 { return self.x.anything(); };
                pub const send = fn(&self, out: &mut impl Sink): void {
                    out.put(self.x.anything());
                    out.flush();
                };
            };
        };
    )") == std::vector<usize>{8});
}

TEST_CASE("a type declared inside a checked type has its methods checked") {
    CHECK(exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const Box = fn(comptime T: type): type where T: Sized {
            return struct {
                x: T,
                pub const View = struct<'r> {
                    x: &'r T,
                    pub const good = fn(&self): i32 { return self.x.area(); };
                    pub const bad = fn(&self): i32 { return self.x.missing(); };
                };
            };
        };
    )") == std::vector<usize>{8});
}

TEST_CASE("a vector of any length is checked like an array") {
    const auto lines{exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const total = fn(comptime T: type, comptime n: usize, x: T, v: @Vector(n, i32)): i32 where T: Sized {
            let doubled = v +% v;
            let picked: @Vector(n, i32) = @select(doubled > v, doubled, @splat(1));
            let sum = @reduce(.add, picked) + picked[0];
            if comptime (n > 4) { return x.missing(); }
            return sum + x.area() + x.missing();
        };
        impl(n: usize) Sized for @Vector(n, i32) {
            pub const area = fn(&self): i32 { return @reduce(.add, *self); };
        }
        const use = fn(comptime n: usize, v: @Vector(n, i32)): i32 { return v.area(); };
        pub const main = fn(): i32 { return use(4, @splat(2)); };
    )")};
    CHECK(lines == std::vector<usize>{7});
}

TEST_CASE("a type constructor that branches on an unknown length is judged past the branch") {
    const auto branch{GENERATE(values<std::string_view>({
        "if comptime (n == 0) { return struct { x: T, pub const f = fn(&self): i32 { return "
        "self.x.missing(); }; }; }",
        "if (n == 0) { return struct { x: T, pub const f = fn(&self): i32 { return "
        "self.x.missing(); }; }; }",
        "const Len = if comptime (n > 4) u16 else u8;",
        "let mut cap: usize = 1; while (cap < n) { cap *= 2; }",
        "let mut cap: usize = 1; for (0..n) |i| { cap += i; }",
        "let mut big = false; if comptime (n > 4) { big = true; }",
        "const cap = match comptime (n) { 0 => @as(usize, 1), _ => n };",
        "const cap = down(n);",
    }))};
    INFO(branch);
    CHECK(exceeded_lines(fmt::format(R"(
        const Sized = interface {{ pub const area = fn(&self): i32; }};
        const down = fn(comptime k: usize): usize {{ if (k == 0) {{ return 0; }} return down(k - 1); }};
        const Box = fn(comptime T: type, comptime n: usize): type where T: Sized {{
            {}
            return struct {{
                items: [n]T,
                pub const good = fn(&self): i32 {{ return self.items[0].area(); }};
                pub const bad = fn(&self): i32 {{ return self.items[0].missing(); }};
            }};
        }};
    )",
                                     branch)) == std::vector<usize>{8});
}

TEST_CASE("a value an undecided branch may have changed isn't judged on") {
    CHECK(exceeded_lines(R"(
        const Sized = interface { pub const area = fn(&self): i32; };
        const Box = fn(comptime T: type, comptime n: usize): type where T: Sized {
            let mut small = false;
            if comptime (n < 4) { small = true; }
            const is_small = small;
            return struct {
                x: T,
                pub const f = fn(&self): i32 {
                    if comptime (is_small) { return self.x.missing(); }
                    return self.x.area();
                };
            };
        };
    )")
              .empty());
}

TEST_CASE("an argument to a bounded type's method meets the bounds the interface gives it") {
    CHECK(exceeded_lines(R"(
        const Sink = interface { pub const put = fn(&mut self, x: i32): void; };
        const Sends = interface { pub const send = fn(&self, out: &mut impl Sink): void; };
        const good = fn(comptime T: type, x: T, out: &mut impl Sink): void where T: Sends { x.send(out); };
        const bad = fn(comptime T: type, x: T, out: &mut impl Sends): void where T: Sends { x.send(out); };
    )") == std::vector<usize>{4});
}

TEST_CASE("an unrolled loop over what can't be iterated is reported where it is used") {
    const std::string body{"const f = fn(comptime n: i32): bool { unroll for (0) |x| { _ = x; } "
                           "_ = n; return true; }; "};
    DISCARD(helpers::analyze_accepted(body));
    const auto run{helpers::analyze_rejected(body + "pub const g = fn(): bool { return f(2); };")};
    CHECK(run.codes() == std::vector{sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC});
}

TEST_CASE("a global can't start as what a method of a global that changes gives") {
    const std::string_view self{GENERATE("&self", "&mut self")};
    INFO(self);
    const auto run{helpers::analyze_rejected(
        fmt::format("const S = struct {{ n: i32, pub const get = fn({}): i32 {{ return self.n; }}; "
                    "}}; let mut s: S = .{{ .n = 1 }}; pub let k = s.get();",
                    self))};
    CHECK(run.codes() == std::vector{sema::error::COMPTIME_EVALUATION_FAILED});
}

TEST_CASE("a derive or an attribute that goes by way of what it is on is a cycle") {
    const std::string_view source{
        GENERATE("@[derive(L.Comparable)] const L = enum : u8 { low = 1 }; "
                 "pub const f = fn(a: L): L { return a; };",
                 "@[derive(S.X)] const S = struct { a: i32 };",
                 "@[inline(@typeInfo(g).function.inline_mode)] const g = fn(comptime T: type, x: "
                 "T): T { return x; }; pub const f = fn(): i32 { return g(i32, 1); };")};
    INFO(source);
    const auto run{helpers::analyze_rejected(source)};
    CHECK(run.codes().front() == sema::error::CYCLIC_DEPENDENCY);
}

TEST_CASE("a field no value can have is reported whichever way its type is first reached") {
    const std::string_view field{GENERATE("noreturn", "@TypeOf(undefined)")};
    const std::string_view use{
        GENERATE("", "pub const f = fn(a: C, b: C): bool { return a == b; };")};
    INFO(field << " " << use);
    const auto run{helpers::analyze_rejected(
        fmt::format("const C = struct {{ n: {} }}; impl builtin.PartialEquatable for C {{}} impl "
                    "builtin.Equatable for C {{}} impl builtin.PartialComparable for C {{}} impl "
                    "builtin.Comparable for C {{}} {}",
                    field,
                    use))};
    CHECK(run.out().diagnostics.size() == 1);
}

TEST_CASE("reading the backing integer of an undefined enum is an error") {
    const auto run{helpers::analyze_rejected(R"(
        const E = enum { a, b };
        const e: E = undefined;
        const n = @backingInt(e);
        pub const main = fn(): i32 { return @intCast(n); };
    )")};
    CHECK(run.codes() == std::vector{sema::error::COMPTIME_EVALUATION_FAILED});
}

TEST_CASE("a jump in an unrolled loop a generic body's check can't run is still read") {
    const std::string_view jump{GENERATE("break", "continue")};
    INFO(jump);
    const auto run{helpers::analyze_rejected(
        fmt::format("const f = fn(comptime n: i32): i32 {{ unroll for ((0)..) |i| {{ "
                    "if (0 == 0) {{ {}; }} _ = i; }} return n; }}; "
                    "pub const g = fn(): i32 {{ return f(2); }};",
                    jump))};
    CHECK(run.codes() == std::vector{sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC});
}

TEST_CASE("the body of a compile-time `while` that can't unwrap its condition is still read") {
    const auto run{helpers::analyze_rejected(
        "const f = fn(it: impl (while (0) |v| { _ = v; })): i32 { _ = it; return 1; }; "
        "pub const g = fn(): i32 { return f(2); };")};
    CHECK_FALSE(run.codes().empty());
}

} // namespace ghoti::tests
