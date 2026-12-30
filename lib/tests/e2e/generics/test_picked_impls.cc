#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// Two sources for one type, through one interface constructor
constexpr std::string_view METERS{R"(
const From = fn(comptime S: type): type {
    return interface { pub const from = fn(value: S): @This(); };
};
const Into = fn(comptime T: type): type { return interface { pub const into = fn(self): T; }; };
const Feet = struct { v: i32 };
const Inch = struct { v: i32 };
const Meters = struct { v: i32 };
impl From(Feet) for Meters {
    pub const from = fn(f: Feet): Meters { return .{ .v = f.v * 3 }; };
}
impl From(Inch) for Meters {
    pub const from = fn(i: Inch): Meters { return .{ .v = i.v * 5 }; };
}
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{METERS} + std::string{body});
}

[[nodiscard]] auto raises(std::string_view body, sema::error code) -> bool {
    return helpers::raised(std::string{METERS} + std::string{body}, code);
}

} // namespace

TEST_CASE("`X.f(v)` is the method of the impl that takes `v` (#1707)") {
    CHECK(run(R"(
        pub const main = fn(): i32 {
            let feet: Feet = .{ .v = 2 };
            let a = Meters.from(feet);
            let b: Meters = .from(Inch{ .v = 2 });
            return a.v * 10 + b.v;
        };
    )") == 70);

    SECTION("a third source, and a reference is read as the value it is of") {
        CHECK(run(R"(
            impl From(bool) for Meters {
                pub const from = fn(b: bool): Meters { return .{ .v = @intFromBool(b) }; };
            }
            const of = fn(f: &Feet): i32 { return Meters.from(f).v; };
            pub const main = fn(): i32 {
                let feet: Feet = .{ .v = 2 };
                return of(&feet) * 10 + Meters.from(true).v;
            };
        )") == 61);
    }

    SECTION("at compile time") {
        CHECK(run(R"(
            const A = Meters.from(Feet{ .v = 2 });
            pub const main = fn(): i32 { return A.v + comptime Meters.from(Inch{ .v = 1 }).v; };
        )") == 11);
    }

    SECTION("a method with a receiver, for any interface") {
        CHECK(run(R"(
            const Scaled = fn(comptime T: type): type {
                return interface { pub const by = fn(&self, n: T): i32; };
            };
            impl Scaled(Feet) for Meters {
                pub const by = fn(&self, n: Feet): i32 { return self.v * n.v; };
            }
            impl Scaled(i32) for Meters { pub const by = fn(&self, n: i32): i32 { return self.v + n; }; }
            pub const main = fn(): i32 {
                let m: Meters = .{ .v = 6 };
                let k: i32 = 4;
                return m.by(Feet{ .v = 7 }) + m.by(k);
            };
        )") == 52);
    }

    SECTION("a move-only source") {
        CHECK(run(R"(
            @[move_only] const Own = struct { v: i32 };
            impl From(Own) for Meters { pub const from = fn(o: Own): Meters { return .{ .v = o.v }; }; }
            pub const main = fn(): i32 {
                let own: Own = .{ .v = 9 };
                return Meters.from(move own).v;
            };
        )") == 9);
    }
}

TEST_CASE("An argument of a source's own type beats one that only converts to it") {
    constexpr std::string_view numbers{R"(
        impl From(u8) for Meters {
            pub const from = fn(n: u8): Meters { return .{ .v = 1 + @as(i32, n) * 0 }; };
        }
        impl From(u32) for Meters {
            pub const from = fn(n: u32): Meters { return .{ .v = 2 + @as(i32, @intCast(n)) * 0 }; };
        }
    )"};
    const auto                 with{
        [&](std::string_view main) { return std::string{numbers} + std::string{main}; }};
    CHECK(run(with(R"(
        pub const main = fn(): i32 {
            let a: u8 = 1;
            let b: u16 = 1;
            let c: u32 = 1;
            // A `u16` only widens to the `u32`
            return Meters.from(a).v * 100 + Meters.from(b).v * 10 + Meters.from(c).v;
        };
    )")) == 122);
    // Both take the literal, so the call has to say which
    CHECK(raises(with("pub const main = fn(): i32 { return Meters.from(3).v; };"),
                 sema::error::AMBIGUOUS_METHOD));
    CHECK(run(with("pub const main = fn(): i32 { return Meters.from(@as(u8, 3)).v; };")) == 1);
    // Only one takes this one
    CHECK(run(with("pub const main = fn(): i32 { return Meters.from(300).v; };")) == 2);
}

TEST_CASE("An untyped literal picks the source with its fields") {
    CHECK(run(R"(
        const Pair = struct { a: i32, b: i32 };
        impl From(Pair) for Meters {
            pub const from = fn(p: Pair): Meters { return .{ .v = p.a * p.b }; };
        }
        pub const main = fn(): i32 { return Meters.from(.{ .a = 6, .b = 7 }).v; };
    )") == 42);
    CHECK(raises("pub const main = fn(): i32 { return Meters.from(.{ .v = 1 }).v; };",
                 sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("A call no source takes names the ones there are") {
    CHECK(raises("pub const main = fn(): i32 { return Meters.from(true).v; };",
                 sema::error::TYPE_MISMATCH));
}

TEST_CASE("Impls of two constructors with one method name stay ambiguous") {
    CHECK(raises(R"(
        const Made = fn(comptime S: type): type {
            return interface { pub const from = fn(value: S): @This(); };
        };
        impl Made(bool) for Meters {
            pub const from = fn(b: bool): Meters { return .{ .v = @intFromBool(b) }; };
        }
        pub const main = fn(): i32 { return Meters.from(true).v; };
    )",
                 sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("A type's own method wins over several impls'") {
    CHECK(run(R"(
        const Mine = struct { v: i32, pub const from = fn(b: bool): i32 { return 4; }; };
        impl From(Feet) for Mine { pub const from = fn(f: Feet): Mine { return .{ .v = f.v }; }; }
        impl From(Inch) for Mine { pub const from = fn(i: Inch): Mine { return .{ .v = i.v }; }; }
        pub const main = fn(): i32 { return Mine.from(true); };
    )") == 4);

    SECTION("one with a `comptime` parameter is no copy of an impl's") {
        CHECK(run(R"(
            const Mine = struct { v: i32, pub const from = fn(comptime c: u8): Mine { return .{ .v = c }; }; };
            impl From(Feet) for Mine { pub const from = fn(f: Feet): Mine { return .{ .v = f.v }; }; }
            const of = fn(comptime T: type, f: Feet): T where T: From(Feet) { return T.from(f); };
            pub const main = fn(): i32 { return Mine.from(3).v * 10 + of(Mine, .{ .v = 5 }).v; };
        )") == 35);
    }
}

TEST_CASE("Several bounds from one constructor pick by the argument too") {
    CHECK(run(R"(
        const both = fn(comptime T: type, a: Feet, b: Inch): [2]T where T: From(Feet), T: From(Inch) {
            return .{ T.from(a), T.from(b) };
        };
        pub const main = fn(): i32 {
            let made = both(Meters, .{ .v = 1 }, .{ .v = 1 });
            return made[0].v * 10 + made[1].v;
        };
    )") == 35);
    CHECK(run(R"(
        const Holds = fn(comptime T: type): type {
            return interface { pub const holds = fn(&self, v: T): bool; };
        };
        impl Holds(Feet) for Meters { pub const holds = fn(&self, v: Feet): bool { return v.v == 1; }; }
        impl Holds(Inch) for Meters { pub const holds = fn(&self, v: Inch): bool { return v.v == 2; }; }
        const both = fn(x: &impl (Holds(Feet) + Holds(Inch))): bool {
            return x.holds(Feet{ .v = 1 }) and x.holds(Inch{ .v = 2 });
        };
        pub const main = fn(): i32 { let m: Meters = .{ .v = 0 }; return @intFromBool(both(&m)); };
    )") == 1);
}

TEST_CASE("A method several impls give is a value where a function type picks it") {
    CHECK(run(R"(
        const apply = fn(f: fn(i: Inch): Meters): i32 { return f(.{ .v = 2 }).v; };
        const each = fn(f: impl Fn(f: Feet): Meters): i32 { return f(.{ .v = 2 }).v; };
        pub const main = fn(): i32 {
            let g: fn(f: Feet): Meters = Meters.from;
            return g(.{ .v = 1 }).v * 10 + apply(Meters.from) + each(Meters.from);
        };
    )") == 46);
    // Bound to a name it is still all of them
    CHECK(run(R"(
        const measure = Meters.from;
        const of_feet: fn(f: Feet): Meters = Meters.from;
        pub const main = fn(): i32 {
            let a = measure(Feet{ .v = 1 }).v * 10 + measure(Inch{ .v = 1 }).v;
            return a + of_feet(.{ .v = 2 }).v;
        };
    )") == 41);
    CHECK(raises(R"(
        const is_null = fn(f: ^fn(b: bool): Meters): bool { return f == nullptr; };
        pub const main = fn(): i32 { return @intFromBool(is_null(Meters.from)); };
    )",
                 sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("Two written impls are told apart by the type of the result") {
    CHECK(run(R"(
        impl Into(Inch) for Feet { pub const into = fn(self): Inch { return .{ .v = self.v * 12 }; }; }
        impl Into(Meters) for Feet { pub const into = fn(self): Meters { return .{ .v = self.v }; }; }
        const take = fn(m: Meters): i32 { return m.v; };
        const made = fn(f: Feet): Inch { return f.into(); };
        pub const main = fn(): i32 {
            let feet: Feet = .{ .v = 2 };
            let i: Inch = feet.into();
            return i.v + take(feet.into()) + made(feet).v;
        };
    )") == 50);

    SECTION("beside a blanket impl of the same interface") {
        CHECK(run(R"(
            impl(S: type, T: type) Into(T) for S where T: From(S) {
                pub const into = fn(self): T { return T.from(self); };
            }
            impl Into(Inch) for Feet { pub const into = fn(self): Inch { return .{ .v = 7 }; }; }
            pub const main = fn(): i32 {
                let feet: Feet = .{ .v = 2 };
                let i: Inch = feet.into();
                let m: Meters = feet.into();
                return i.v * 10 + m.v;
            };
        )") == 76);
    }

    SECTION("a function with no receiver") {
        CHECK(run(R"(
            const Zero = fn(comptime T: type): type { return interface { pub const zero = fn(): T; }; };
            impl Zero(i32) for Feet { pub const zero = fn(): i32 { return 3; }; }
            impl Zero(Inch) for Feet { pub const zero = fn(): Inch { return .{ .v = 4 }; }; }
            pub const main = fn(): i32 {
                let a: i32 = Feet.zero();
                let b: Inch = Feet.zero();
                return a * 10 + b.v;
            };
        )") == 34);
    }

    CHECK(raises(R"(
        impl Into(Inch) for Feet { pub const into = fn(self): Inch { return .{ .v = 1 }; }; }
        impl Into(Meters) for Feet { pub const into = fn(self): Meters { return .{ .v = 1 }; }; }
        pub const main = fn(): i32 { let f: Feet = .{ .v = 1 }; let b: bool = f.into(); return 0; };
    )",
                 sema::error::NON_CALLABLE_EXPRESSION));
}

TEST_CASE("An impl's parameter may be only in its interface, and the argument gives it") {
    constexpr std::string_view any{R"(
        const Any = struct { v: i32 };
        impl(E: type) From(E) for Any where (@typeInfo(E) == .enum) {
            pub const from = fn(e: E): Any { return .{ .v = @intCast(@backingInt(e)) }; };
        }
        const Color = enum { red, green, blue };
    )"};
    const auto with{[&](std::string_view main) { return std::string{any} + std::string{main}; }};
    CHECK(run(with(R"(
        const of = fn(comptime T: type, c: Color): T where T: From(Color) { return T.from(c); };
        pub const main = fn(): i32 {
            let a: Any = .from(Color.blue);
            let f: fn(c: Color): Any = Any.from;
            return Any.from(Color.green).v * 100 + a.v * 10 + of(Any, .green).v + f(.green).v;
        };
    )")) == 122);
    CHECK(raises(with("pub const main = fn(): i32 { return Any.from(true).v; };"),
                 sema::error::TYPE_MISMATCH));

    SECTION("beside a source that is written out") {
        CHECK(run(with(R"(
            impl From(Feet) for Any { pub const from = fn(f: Feet): Any { return .{ .v = f.v }; }; }
            pub const main = fn(): i32 {
                return Any.from(Color.blue).v * 10 + Any.from(Feet{ .v = 7 }).v;
            };
        )")) == 27);
    }

    SECTION("behind a slice") {
        CHECK(run(R"(
            const Total = struct { v: i32 };
            impl(T: type) From([]T) for Total {
                pub const from = fn(xs: []T): Total { return .{ .v = @intCast(xs.len) }; };
            }
            pub const main = fn(): i32 {
                let xs: [3]u8 = .{ 1, 2, 3 };
                return Total.from(xs[0..]).v;
            };
        )") == 3);
    }
}

TEST_CASE("`.f(v)` finds what impls give a type with no members of its own") {
    CHECK(run(R"(
        impl From(Feet) for i32 { pub const from = fn(f: Feet): i32 { return f.v; }; }
        impl From(Inch) for i32 { pub const from = fn(i: Inch): i32 { return i.v * 2; }; }
        impl From(Feet) for bool { pub const from = fn(f: Feet): bool { return f.v == 2; }; }
        pub const main = fn(): i32 {
            let a: i32 = .from(Feet{ .v = 2 });
            let b: i32 = .from(Inch{ .v = 2 });
            let c: bool = .from(Feet{ .v = 2 });
            return a * 10 + b + @intFromBool(c);
        };
    )") == 25);
    CHECK(raises("pub const main = fn(): i32 { let a: i32 = .from(Feet{ .v = 2 }); return a; };",
                 sema::error::TYPE_MISMATCH));
    CHECK(raises("pub const main = fn(): i32 { let a: i32 = .make(Feet{ .v = 2 }); return a; };",
                 sema::error::TYPE_USED_AS_VALUE));
}

TEST_CASE("A branch that waits for its type picks in each arm, on a number's type too") {
    CHECK(run(R"(
        impl From(Feet) for i32 { pub const from = fn(f: Feet): i32 { return f.v; }; }
        impl From(Inch) for i32 { pub const from = fn(i: Inch): i32 { return i.v * 2; }; }
        const of = fn(on: bool): i32 {
            let n: i32 = if (on) .from(Feet{ .v = 3 }) else .from(Inch{ .v = 5 });
            return n;
        };
        pub const main = fn(): i32 { return of(true) * 10 + of(false); };
    )") == 40);
}

TEST_CASE("A closure copies a receiver that every impl's method only reads") {
    constexpr std::string_view read{R"(
        const Read = fn(comptime T: type): type { return interface { pub const get = fn(&self, n: T): i32; }; };
        const C = struct { v: i32 };
        impl Read(i32) for C { pub const get = fn(&self, n: i32): i32 { return self.v + n; }; }
        impl Read(bool) for C { pub const get = fn(&self, b: bool): i32 { _ = b; return self.v; }; }
        pub const main = fn(): i32 {
            let mut c: C = .{ .v = 1 };
            let read = fn(): i32 { return c.get(true); };
            c.v = 2;
            return read();
        };
    )"};
    CHECK(run(read) == 1);
}

TEST_CASE("A `comptime impl Fn` parameter keeps the method picked for it") {
    CHECK(run(R"(
        const each = fn(comptime f: impl Fn(f: Feet): Meters): i32 { return f(.{ .v = 2 }).v; };
        pub const main = fn(): i32 { return each(Meters.from); };
    )") == 6);
}

TEST_CASE("A method that borrows its argument solves its impl's parameter from a value") {
    CHECK(run(R"(
        const Any = struct { v: i32 };
        impl(T: type) From(&T) for Any {
            pub const from = fn(x: &T): Any { return .{ .v = @intCast(@sizeOf(@TypeOf(*x))) }; };
        }
        pub const main = fn(): i32 {
            let n: i64 = 3;
            return Any.from(n).v * 10 + Any.from(&n).v;
        };
    )") == 88);
}

TEST_CASE("Only impls that take the arguments wait for a result") {
    constexpr std::string_view convert{R"(
        const Convert = fn(comptime A: type, comptime R: type): type {
            return interface { pub const conv = fn(a: A): R; };
        };
        const Token = struct { v: i32 };
        impl Convert(bool, u8) for Token { pub const conv = fn(a: bool): u8 { return @intFromBool(a); }; }
    )"};
    const auto                 with{
        [&](std::string_view rest) { return std::string{convert} + std::string{rest}; }};
    // The open impl takes an `i32`, so the other's is the only one there is
    CHECK(run(with(R"(
        impl(R: type) Convert(i32, R) for Token { pub const conv = fn(a: i32): R { return @intCast(a); }; }
        pub const main = fn(): i32 {
            let answer = Token.conv(true);
            let n: i32 = 5;
            let wide: i64 = Token.conv(n);
            return answer * 10 + @as(i32, @intCast(wide));
        };
    )")) == 15);
    // One the result fixes has to take the argument as well
    CHECK(run(with(R"(
        impl(A: type) Convert(A, i32) for Token { pub const conv = fn(a: A): i32 { _ = a; return 7; }; }
        impl Convert(Feet, bool) for Token { pub const conv = fn(a: Feet): bool { return a.v > 0; }; }
        pub const main = fn(): i32 {
            let n: i32 = Token.conv(Feet{ .v = 1 });
            let b: bool = Token.conv(Feet{ .v = 1 });
            return n * 10 + @intFromBool(b);
        };
    )")) == 71);
}

TEST_CASE("Open impls of two constructors with one method name are ambiguous") {
    CHECK(raises(R"(
        const I = fn(comptime T: type): type { return interface { pub const f = fn(a: T): i32; }; };
        const J = fn(comptime T: type): type { return interface { pub const f = fn(a: []T): i32; }; };
        const X = struct { v: i32 };
        impl(T: type) I(T) for X { pub const f = fn(a: T): i32 { _ = a; return 1; }; }
        impl(T: type) J(T) for X { pub const f = fn(a: []T): i32 { _ = a; return 2; }; }
        pub const main = fn(): i32 { return X.f(true); };
    )",
                 sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("A generic method is picked by the parameters that have a type of their own") {
    CHECK(run(R"(
        const Mode = fn(comptime S: type): type {
            return interface { pub const f = fn(value: S, comptime mode: bool): i32; };
        };
        const X = struct { v: i32 };
        impl Mode(i32) for X { pub const f = fn(value: i32, comptime mode: bool): i32 { return value + @intFromBool(mode); }; }
        impl Mode(bool) for X { pub const f = fn(value: bool, comptime mode: bool): i32 { return @intFromBool(value and mode); }; }
        pub const main = fn(): i32 {
            let n: i32 = 4;
            return X.f(n, true) * 10 + X.f(true, true);
        };
    )") == 51);
}

TEST_CASE("A literal fits a source only with every field, value and variant it needs") {
    CHECK(run(R"(
        const Red = enum { red };
        const Blue = enum { blue };
        const Two = struct { v: i32, w: i32 };
        const Flag = struct { on: bool };
        const Count = struct { on: i32 };
        const Pair = struct { i32, bool };
        const Triple = struct { i32, bool, i32 };
        const X = struct { v: i32 };
        impl From(Red) for X { pub const from = fn(r: Red): X { _ = r; return .{ .v = 1 }; }; }
        impl From(Blue) for X { pub const from = fn(b: Blue): X { _ = b; return .{ .v = 2 }; }; }
        impl From(Two) for X { pub const from = fn(t: Two): X { return .{ .v = t.v + t.w }; }; }
        impl From(Feet) for X { pub const from = fn(f: Feet): X { return .{ .v = f.v }; }; }
        impl From(Flag) for X { pub const from = fn(f: Flag): X { return .{ .v = @intFromBool(f.on) }; }; }
        impl From(Count) for X { pub const from = fn(c: Count): X { return .{ .v = c.on }; }; }
        impl From(Pair) for X { pub const from = fn(p: Pair): X { return .{ .v = p[0] }; }; }
        impl From(Triple) for X { pub const from = fn(t: Triple): X { return .{ .v = t[2] }; }; }
        pub const main = fn(): i32 {
            let named = X.from(.red).v + X.from(.blue).v * 2;
            let fields = X.from(.{ .v = 3 }).v + X.from(.{ .v = 3, .w = 4 }).v;
            let values = X.from(.{ .on = true }).v + X.from(.{ .on = 6 }).v;
            return named + fields + values + X.from(.{ 8, true }).v + X.from(.{ 8, true, 9 }).v;
        };
    )") == 5 + 10 + 7 + 17);
}

TEST_CASE("A name bound to several impls' method says why its call can't pick one") {
    CHECK(raises(R"(
        const Zero = fn(comptime T: type): type { return interface { pub const zero = fn(): T; }; };
        impl Zero(i32) for Feet { pub const zero = fn(): i32 { return 3; }; }
        impl Zero(bool) for Feet { pub const zero = fn(): bool { return true; }; }
        const zero = Feet.zero;
        pub const main = fn(): i32 { let x: i32 = zero(); return x; };
    )",
                 sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("Of the impls a result leaves, the one that takes the arguments as they are is picked") {
    CHECK(run(R"(
        const Convert = fn(comptime A: type, comptime B: type): type {
            return interface { pub const conv = fn(a: A): B; };
        };
        const Token = struct {};
        impl(A: type) Convert(A, u32) for Token {
            pub const conv = fn(a: A): u32 { _ = a; return @sizeOf(A); };
        }
        impl Convert(u16, bool) for Token { pub const conv = fn(a: u16): bool { return a > 0; }; }
        pub const main = fn(): i32 {
            let x: u16 = 1;
            let n: u32 = Token.conv(x);
            let b: bool = Token.conv(x);
            return @intCast(n * 10 + @intFromBool(b));
        };
    )") == 21);
}

TEST_CASE("A list picks the vector with as many lanes") {
    constexpr std::string_view takes{R"(
        const Take = fn(comptime A: type): type { return interface { pub const take = fn(a: A): i32; }; };
        const Two = struct { v: @Vector(2, i32) };
        const Four = struct { v: @Vector(4, i32) };
        const Lanes = struct {};
        impl Take(Two) for Lanes { pub const take = fn(a: Two): i32 { _ = a; return 2; }; }
        impl Take(Four) for Lanes { pub const take = fn(a: Four): i32 { _ = a; return 4; }; }
    )"};
    CHECK(run(std::string{takes} + R"(
        pub const main = fn(): i32 {
            return Lanes.take(.{ .v = .{ 1, 2 } }) * 10 + Lanes.take(.{ .v = .{ 1, 2, 3, 4 } });
        };
    )") == 24);
    CHECK(raises(std::string{takes} +
                     "pub const main = fn(): i32 { return Lanes.take(.{ .v = .{ 1, 2, 3 } }); };",
                 sema::error::TYPE_MISMATCH));
    CHECK(
        raises(std::string{takes} +
                   "pub const main = fn(): i32 { return Lanes.take(.{ .v = .{ true, false } }); };",
               sema::error::TYPE_MISMATCH));
}

TEST_CASE("A call that can't pick says what there is and how to choose") {
    const auto unclear{helpers::type_check_diags(
        "const From = fn(comptime S: type): type { return interface { pub const from = fn(s: S): "
        "i32; }; };"
        "const M = struct {};"
        "impl From(u8) for M { pub const from = fn(s: u8): i32 { return s; }; }"
        "impl From(u32) for M { pub const from = fn(s: u32): i32 { _ = s; return 0; }; }"
        "pub const main = fn(): i32 { return M.from(3); };")};
    REQUIRE(unclear.has_code(sema::error::AMBIGUOUS_METHOD));
    CHECK(unclear.message_contains("`From(u8)` and `From(u32)`"));
    CHECK(unclear.message_contains("@as(T, x)"));
}

TEST_CASE("A constant picks by its type, not by the value it holds") {
    CHECK(run(R"(
        const Width = fn(comptime S: type): type { return interface { pub const width = fn(s: S): i32; }; };
        const M = struct {};
        impl Width(u8) for M { pub const width = fn(s: u8): i32 { _ = s; return 1; }; }
        impl Width(u32) for M { pub const width = fn(s: u32): i32 { _ = s; return 2; }; }
        const n: u16 = 1;
        const selected = M.width(n);
        pub const main = fn(): i32 { return selected; };
    )") == 2);
}

TEST_CASE("A method picked by a function type may be named through a namespace") {
    CHECK(run(R"(
        const units = struct { pub const Length = Meters; };
        const each = fn(f: fn(v: Feet): Meters, g: fn(v: Inch): Meters): i32 {
            return f(.{ .v = 2 }).v * 10 + g(.{ .v = 1 }).v;
        };
        pub const main = fn(): i32 {
            const picked: fn(v: Feet): Meters = units.Length.from;
            return each(units.Length.from, units.Length.from) + picked(.{ .v = 1 }).v;
        };
    )") == 68);
}

} // namespace ghoti::tests
