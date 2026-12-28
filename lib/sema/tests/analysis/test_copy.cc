#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

auto rejects(std::string_view source, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(source, sema::diagnostic{code, std::pair{line, column}});
}

constexpr std::string_view AGREEMENT_PRELUDE{R"(
@[move_only] const Conn = struct { fd: i32 };
const Pair = struct { conn: Conn, n: i32 };
const Counter = struct { mut hits: u32 };
const Point = struct { x: i32, y: i32 };
const make = fn(comptime T: type): T { return undefined; };
)"};

[[nodiscard]] auto message_of(std::string_view source) -> std::string {
    const auto found{helpers::analysis_diagnostics(source)};
    REQUIRE(found.errors.size() == 1);
    return found.errors.begin()->get_message().value_or(std::string{});
}

// A function whose body copies a value of `type`
[[nodiscard]] auto copying(std::string_view type) -> std::string {
    return fmt::format("{}pub const f = fn(): usize {{\n    let a = make({});\n    let b = a;\n"
                       "    return @sizeOf(@TypeOf(a)) + @sizeOf(@TypeOf(b));\n}};\n",
                       AGREEMENT_PRELUDE,
                       type);
}

// A compile-time block that asserts `type` is `Copy`, or that it isn't
[[nodiscard]] auto asking(std::string_view type, bool copied) -> std::string {
    return fmt::format("{}comptime {{ @assert({}@implements({}, builtin.Copy)); }}\n",
                       AGREEMENT_PRELUDE,
                       copied ? "" : "!",
                       type);
}

} // namespace

TEST_CASE("Numbers, enums, pointers, references, slices and functions are `Copy`") {
    helpers::expect_accepted(R"(
const Color = enum { red, green };
const add = fn(a: i32, b: i32): i32 { return a + b; };
const Erased = struct { run: fn(): void };
const Extern = struct { run: extern fn(): void };
comptime {
    for (.{
        u8, i64, f32, bool, void, Color, ^u8, ^mut u8, &u8, &mut u8, []u8, []mut u8,
        @TypeOf(add), @TypeOf(&add), Erased, Extern, @Vector(4, f32),
    }) |T| {
        @assert(@implements(T, builtin.Copy));
        @assert(!@implements(T, !builtin.Copy));
    }
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A struct, union, array or tuple is `Copy` when everything it holds is") {
    helpers::expect_accepted(R"(
@[move_only] const Conn = struct { fd: i32 };
const Point = struct { x: i32, y: f64 };
const Shape = union(enum) { dot: Point, none: void };
const Line = struct { from: Point, to: Point, kind: Shape };
const Pair = struct { conn: Conn, n: i32 };
const Slot = union(enum) { open: Pair, closed: void };
const Nested = struct { slots: [2]Slot };
comptime {
    for (.{ Point, Shape, Line, [4]Line, struct { u8, Point }, [0]Point }) |T| {
        @assert(@implements(T, builtin.Copy));
    }
    for (.{ Conn, Pair, Slot, Nested, [2]Conn, struct { u8, Conn }, [2][2]Pair }) |T| {
        @assert(!@implements(T, builtin.Copy));
        @assert(@implements(T, !builtin.Copy));
    }
    // A reference to one is copied like any reference
    @assert(@implements(&Conn, builtin.Copy));
    @assert(@implements([]Pair, builtin.Copy));
    @assert(@implements(^mut Nested, builtin.Copy));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("`@[move_only]` on a union, an enum and a type constructor's result isn't `Copy`") {
    helpers::expect_accepted(R"(
@[move_only] const Handle = union(enum) { open: i32, closed: void };
@[move_only] const Mode = enum { read, write };
@[move_only] const Owned = fn(comptime T: type): type {
    return struct { value: T };
};
const Plain = fn(comptime T: type): type { return struct { value: T }; };
comptime {
    @assert(!@implements(Handle, builtin.Copy));
    @assert(!@implements(Mode, builtin.Copy));
    @assert(!@implements(Owned(u8), builtin.Copy));
    @assert(@implements(Plain(u8), builtin.Copy));
    @assert(!@implements(Plain(Mode), builtin.Copy));
    @assert(!@implements(Plain(Plain(Owned(u8))), builtin.Copy));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A struct with a `mut` field, and what holds one, isn't `Copy`") {
    helpers::expect_accepted(R"(
const Counter = struct { mut hits: u32, name: u8 };
const Stats = struct { calls: Counter, label: u8 };
comptime {
    @assert(!@implements(Counter, builtin.Copy));
    @assert(!@implements(Stats, builtin.Copy));
    @assert(!@implements([3]Stats, builtin.Copy));
    @assert(@implements(&Counter, builtin.Copy));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A pinned type isn't `Copy`: a `@[pinned]` struct, a generator and a future") {
    helpers::expect_accepted(R"(
@[pinned] const Node = struct { next: ^Node, value: i32 };
const count = gen fn(n: u32): u32 {
    for (0..n) |i| { yield i; }
};
const later = async fn(): u32 { return 1; };
const check = fn(value: &auto): void {
    comptime @assert(!@implements(@TypeOf(*value), builtin.Copy));
};
pub const main = fn(): i32 {
    comptime @assert(!@implements(Node, builtin.Copy));
    comptime @assert(!@implements(struct { u8, Node }, builtin.Copy));
    let numbers = count(3);
    check(&numbers);
    let pending = later();
    check(&pending);
    return 0;
};
)");
}

TEST_CASE("A closure is `Copy` when every capture it holds by value is") {
    helpers::expect_accepted(R"(
@[move_only] const Conn = struct { fd: i32 };
const check = fn(f: &auto, comptime copied: bool): void {
    comptime @assert(@implements(@TypeOf(*f), builtin.Copy) == copied);
};
pub const main = fn(): i32 {
    let n: i32 = 1;
    let mut total: i32 = 0;
    let conn: Conn = .{ .fd = 3 };
    let lent: Conn = .{ .fd = 4 };
    check(&fn(): i32 { return 2; }, true);
    check(&fn(): i32 |n| { return n; }, true);
    check(&fn(): i32 |&n| { return n; }, true);
    check(&fn(): void |&mut total| { total += 1; }, true);
    check(&fn(): i32 |mut n| { n += 1; return n; }, true);
    check(&fn(): i32 |&lent| { return lent.fd; }, true);
    check(&fn(): i32 |move conn| { return conn.fd; }, false);
    return total;
};
)");
}

TEST_CASE("A `Copy` bound is checked like any bound, and says what is in the way") {
    constexpr std::string_view PRELUDE{R"(
@[move_only] const Conn = struct { fd: i32 };
const Pair = struct { conn: Conn, n: i32 };
const Counter = struct { mut hits: u32 };
const duplicate = fn(comptime T: type, value: &T): T where T: builtin.Copy { return *value; };
const twice = fn(value: impl builtin.Copy): void { _ = value; };
)"};
    const auto                 with{[&](std::string_view body) {
        return std::string{PRELUDE} + "pub const main = fn(): i32 {\n" + std::string{body} +
               "\n    return 0;\n};\n";
    }};

    helpers::expect_accepted(with("    let n: i32 = 4;\n    twice(duplicate(i32, &n));\n"
                                  "    twice(&n);\n    twice(\"text\");"));

    SECTION("a `where` clause") {
        rejects(with("    let c: Conn = .{ .fd = 1 };\n    _ = &duplicate(Conn, &c);"),
                error::UNMET_BOUND,
                8,
                18);
    }

    SECTION("an `impl` parameter, whose error says what bars the copy") {
        rejects(with("    twice(Conn{ .fd = 1 });"), error::UNSATISFIED_BOUND, 7, 14);
        CHECK(message_of(with("    twice(Conn{ .fd = 1 });")).contains("it is `@[move_only]`"));
        CHECK(message_of(with("    twice(Pair{ .conn = .{ .fd = 1 }, .n = 2 });"))
                  .contains("it holds a 'Conn' in `.conn`, which is `@[move_only]`"));
        CHECK(message_of(with("    twice(Counter{ .hits = 1 });"))
                  .contains("it has a `mut` field, `hits`"));
        CHECK(message_of(with("    twice([2]Counter{ .{ .hits = 1 }, .{ .hits = 2 } });"))
                  .contains("it holds a 'Counter' in `[..]`, which has a `mut` field, `hits`"));
    }
}

TEST_CASE("`!Copy` takes only a type that is never copied, with no impl to say so") {
    constexpr std::string_view PRELUDE{R"(
@[move_only] const Conn = struct { fd: i32 };
const Pair = struct { conn: Conn, n: i32 };
const close = fn(comptime T: type, value: T): void where T: !builtin.Copy { _ = &value; };
const drop = fn(value: impl !builtin.Copy): void { _ = &value; };
)"};
    const auto                 with{[&](std::string_view body) {
        return std::string{PRELUDE} + "pub const main = fn(): i32 {\n" + std::string{body} +
               "\n    return 0;\n};\n";
    }};

    helpers::expect_accepted(with("    close(Conn, .{ .fd = 1 });\n"
                                  "    close(Pair, .{ .conn = .{ .fd = 1 }, .n = 2 });\n"
                                  "    drop(Conn{ .fd = 2 });"));
    rejects(with("    close(i32, 4);"), error::UNMET_BOUND, 6, 9);
    rejects(with("    drop(4i32);"), error::UNSATISFIED_BOUND, 6, 9);
}

TEST_CASE("A type parameter is `Copy` only when its bounds say so") {
    helpers::expect_accepted(R"(
const Show = interface { pub const show = fn(&self): i32; };
const Value = interface : builtin.Copy { pub const get = fn(&self): i32; };
const twice = fn(value: impl builtin.Copy): void { _ = value; };
const forward = fn(comptime T: type, x: &T): void where T: builtin.Copy { twice(*x); };
const through = fn(comptime T: type, x: &T): void where T: Value { twice(*x); };
const both = fn(comptime T: type, x: &T): void where T: Show + builtin.Copy { twice(*x); };
pub const main = fn(): i32 { return 0; };
)");
    rejects(R"(
const Show = interface { pub const show = fn(&self): i32; };
const twice = fn(value: &impl builtin.Copy): void { _ = value; };
const forward = fn(comptime T: type, x: &T): void where T: Show { twice(x); };
pub const main = fn(): i32 { return 0; };
)",
            error::BODY_EXCEEDS_BOUNDS,
            3,
            71);
}

TEST_CASE("An interface can require `Copy` of its implementers") {
    helpers::expect_accepted(R"(
const Value = interface : builtin.Copy { pub const get = fn(&self): i32; };
const Job = struct { n: i32 };
impl Value for Job { pub const get = fn(&self): i32 { return self.n; }; }
pub const main = fn(): i32 { return (Job{ .n = 0 }).get(); };
)");
    rejects(R"(
const Value = interface : builtin.Copy { pub const get = fn(&self): i32; };
@[move_only] const Job = struct { n: i32 };
impl Value for Job { pub const get = fn(&self): i32 { return self.n; }; }
pub const main = fn(): i32 { return 0; };
)",
            error::MISSING_REQUIRED_IMPL,
            3,
            0);
}

TEST_CASE("No impl says whether a type is `Copy`") {
    rejects(R"(
@[move_only] const Conn = struct { fd: i32 };
impl builtin.Copy for Conn {}
pub const main = fn(): i32 { return 0; };
)",
            error::ILLEGAL_COPY_IMPL,
            2,
            0);
    rejects(R"(
const Point = struct { x: i32 };
impl !builtin.Copy for Point {}
pub const main = fn(): i32 { return 0; };
)",
            error::ILLEGAL_COPY_IMPL,
            2,
            0);
    rejects(R"(
const Box = fn(comptime T: type): type { return struct { value: T }; };
impl(T: type) builtin.Copy for Box(T) {}
pub const main = fn(): i32 { return 0; };
)",
            error::ILLEGAL_COPY_IMPL,
            2,
            0);
}

TEST_CASE("Impls bounded by `Copy` and `!Copy`, or over a move-only type, never overlap") {
    helpers::expect_accepted(R"(
@[move_only] const Conn = struct { fd: i32 };
const Describe = interface { pub const describe = fn(&self): i32; };
impl(T: type) Describe for T where T: builtin.Copy {
    pub const describe = fn(&self): i32 { return 1; };
}
impl Describe for Conn {
    pub const describe = fn(&self): i32 { return 2; };
}

const Release = interface { pub const release = fn(&self): i32; };
impl(T: type) Release for T where T: builtin.Copy {
    pub const release = fn(&self): i32 { return 1; };
}
impl(T: type) Release for T where T: !builtin.Copy {
    pub const release = fn(&self): i32 { return 2; };
}
pub const main = fn(): i32 {
    let c: Conn = .{ .fd = 1 };
    let n: i32 = 4;
    return c.describe() + n.describe() + c.release() + n.release();
};
)");
}

TEST_CASE("A bounded body copies a type parameter only when `Copy` is among its bounds") {
    constexpr std::string_view PRELUDE{R"(
const Show = interface { pub const show = fn(&self): i32; };
const Value = interface : builtin.Copy { pub const get = fn(&self): i32; };
)"};
    const auto                 with{[&](std::string_view generic) {
        return std::string{PRELUDE} + std::string{generic} +
               "\npub const main = fn(): i32 { return 0; };\n";
    }};

    SECTION("a binding copied, a value read out of a reference, and a type that holds one") {
        rejects(with("const twice = fn(comptime T: type, x: T): i32 where T: Show {\n"
                     "    let y = x;\n    return y.show() + x.show();\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                4,
                4);
        rejects(with("const read = fn(comptime T: type, p: &T): T where T: Show {\n"
                     "    return *p;\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                4,
                11);
        rejects(with("const both = fn(comptime T: type, xs: [2]T): i32 where T: Show {\n"
                     "    let ys = xs;\n    return ys[0].show() + xs[1].show();\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                4,
                4);
    }

    SECTION("a slice's items taken by value, and a by-value `self` called twice") {
        rejects(with("const total = fn(comptime T: type, xs: []T): i32 where T: Show {\n"
                     "    let mut sum: i32 = 0;\n    for (xs) |x| { sum += x.show(); }\n"
                     "    return sum;\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                5,
                14);
        rejects(with("const Eat = interface { pub const eat = fn(self): i32; };\n"
                     "const twice = fn(comptime T: type, x: T): i32 where T: Eat {\n"
                     "    let first = x.eat();\n    return first + x.eat();\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                6,
                24);
    }

    SECTION("a `!Copy` bound says the type is never copied") {
        rejects(with("const twice = fn(comptime T: type, x: T): i32 where T: Show + !builtin.Copy "
                     "{\n    let y = x;\n    return y.show() + x.show();\n};"),
                error::BODY_EXCEEDS_BOUNDS,
                4,
                4);
    }

    SECTION("a parameterized impl's methods") {
        rejects(with("const Box = fn(comptime T: type): type { return struct { value: T }; };\n"
                     "impl(T: type) Show for Box(T) where T: Show {\n"
                     "    pub const show = fn(&self): i32 {\n        let inner = self.value;\n"
                     "        return inner.show();\n    };\n}"),
                error::BODY_EXCEEDS_BOUNDS,
                6,
                24);
    }

    SECTION("a `Copy` bound, a move, a reference and a hand-on copy nothing they may not") {
        helpers::expect_accepted(with(R"(
const twice = fn(comptime T: type, x: T): i32 where T: Show + builtin.Copy {
    let y = x;
    return y.show() + x.show();
};
const through = fn(comptime T: type, x: T): i32 where T: Value {
    let y = x;
    return y.get() + x.get();
};
const moved = fn(comptime T: type, x: T): i32 where T: Show {
    let y = move x;
    return y.show();
};
const lent = fn(comptime T: type, x: &T): i32 where T: Show { return x.show(); };
const look = fn(x: &auto): i32 { return @sizeOf(@TypeOf(x)); };
const borrowed = fn(comptime T: type, x: T, xs: []T): i32 where T: Show {
    let mut sum = look(x) + lent(T, x) + look(x);
    for (xs) |&each| { sum += each.show(); }
    return sum + x.show();
};
const Same = interface { pub const same = fn(&self, other: &@This()): bool; };
const alike = fn(comptime T: type, a: T, b: T): bool where T: Same {
    return a.same(b) and b.same(a);
};
const handed = fn(comptime T: type, x: T): T where T: Show { return x; };
const wrapped = fn(comptime T: type, x: T): struct { T, i32 } where T: Show {
    return .{ x, 1 };
};
const read = fn(comptime T: type, p: &T): T where T: Show + builtin.Copy { return *p; };
const Box = fn(comptime T: type): type { return struct { value: T }; };
impl(T: type) Show for Box(T) where T: Show {
    pub const show = fn(&self): i32 { return self.value.show(); };
})"));
    }

    SECTION("an unbounded parameter beside a bounded one stays duck-typed") {
        helpers::expect_accepted(with(R"(
const pair = fn(comptime T: type, comptime U: type, x: &T, u: U): i32 where T: Show {
    let v = u;
    let w = u;
    return x.show() + @sizeOf(@TypeOf(v)) + @sizeOf(@TypeOf(w));
};)"));
    }
}

TEST_CASE("A copy the bounds don't allow offers to add `Copy` to them") {
    const auto found{helpers::analysis_diagnostics(R"(
const Show = interface { pub const show = fn(&self): i32; };
const twice = fn(comptime T: type, x: T): i32 where T: Show {
    let y = x;
    return y.show() + x.show();
};
pub const main = fn(): i32 { return 0; };
)")};
    REQUIRE(found.errors.size() == 1);
    const auto fixes{found.errors[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    REQUIRE(fixes[0].edits.size() == 1);
    CHECK(fixes[0].edits[0].replacement == " + builtin.Copy");
}

TEST_CASE("`Copy` holds for each type a body may copy") {
    const auto type{GENERATE(as<std::string_view>{},
                             "Point",
                             "[2]Point",
                             "struct { Point, u8 }",
                             "&Conn",
                             "[]Counter",
                             "^mut Pair")};
    CAPTURE(type);
    helpers::expect_accepted(copying(type));
    helpers::expect_accepted(asking(type, true));
}

TEST_CASE("`Copy` fails for each type whose copy is `MOVE_ONLY_COPY`") {
    const auto type{GENERATE(as<std::string_view>{},
                             "Conn",
                             "Pair",
                             "Counter",
                             "[2]Pair",
                             "struct { u8, Counter }",
                             "[1][1]Conn")};
    CAPTURE(type);
    rejects(copying(type), error::MOVE_ONLY_COPY, 8, 4);
    helpers::expect_accepted(asking(type, false));
}

} // namespace ghoti::tests
