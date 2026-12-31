#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view LENGTHS{R"(
const Feet = struct { v: i32 };
const Inch = struct { v: i32 };
const Meters = struct { v: i32 };
impl builtin.From(Feet) for Meters {
    pub const from = fn(f: Feet): Meters { return .{ .v = f.v * 3 }; };
}
impl builtin.From(Inch) for Meters {
    pub const from = fn(i: Inch): Meters { return .{ .v = i.v * 5 }; };
}
const Odd = enum { odd };
const Even = struct { v: i32 };
impl builtin.TryFrom(i32) for Even {
    pub const Error = Odd;
    pub const try_from = fn(x: i32): builtin.Result(Even, Odd) {
        if (@mod(x, 2) != 0) { return .err(.odd); }
        return .ok(.{ .v = x });
    };
}
)"};

constexpr std::string_view VIEWS{R"(
const View = struct<'r> { s: []'r u8 };
impl<'a> builtin.From([]'a u8) for View<'a> {
    pub const from = fn(s: []'a u8): View<'a> { return .{ .s = s }; };
}
const Own = struct { n: usize };
impl builtin.From([]u8) for Own { pub const from = fn(s: []u8): Own { return .{ .n = s.len }; }; }
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{LENGTHS} + std::string{body});
}

[[nodiscard]] auto raises(std::string_view body, sema::error code) -> bool {
    return helpers::raised(std::string{LENGTHS} + std::string{body}, code);
}

// Whether `@implements(type, iface)` holds beside the lengths
[[nodiscard]] auto implements(std::string_view type, std::string_view iface) -> bool {
    return run(fmt::format("pub const main = fn(): i32 {{ return @intFromBool(@implements({}, "
                           "builtin.{})); }};",
                           type,
                           iface)) == 1;
}

} // namespace

TEST_CASE("Every `From` gives an `Into`, a `TryFrom` and a `TryInto` (#1708)") {
    CHECK(run(R"(
        const wide = fn(x: impl builtin.Into(Meters)): i32 { return x.into().v; };
        pub const main = fn(): i32 {
            let feet: Feet = .{ .v = 2 };
            let m: Meters = feet.into();
            let tried: builtin.Result(Meters, noreturn) = feet.try_into();
            let again = Meters.try_from(Inch{ .v = 1 });
            return m.v + tried.unwrap().v + again.unwrap().v + wide(Inch{ .v = 2 });
        };
    )") == 6 + 6 + 5 + 10);

    SECTION("a `TryFrom` gives a `TryInto`, also through `?`") {
        CHECK(run(R"(
            const half = fn(x: i32): builtin.Result(i32, Odd) {
                let e: Even = x.try_into()?;
                return .ok(e.v / 2);
            };
            pub const main = fn(): i32 {
                let a = Even.try_from(8i32).unwrap_or(.{ .v = 0 });
                let b: builtin.Result(Even, Odd) = 3i32.try_into();
                return a.v * 10 + half(6).unwrap_or(0) + @intFromBool(b.is_err()) + half(5).unwrap_or(4);
            };
        )") == 80 + 3 + 1 + 4);
    }
}

TEST_CASE("What converts with nothing written is a `From`") {
    CHECK(run(R"(
        const wide = fn(x: impl builtin.Into(u64)): u64 { return x.into(); };
        pub const main = fn(): i32 {
            let a: u8 = 7;
            let b: u32 = a.into();
            let c: builtin.Option(u8) = .from(a);
            let m = Meters.from(Meters{ .v = 4 });
            return @intCast(b + c.unwrap_or(0) + u32.from(a) + wide(a)) + m.v;
        };
    )") == 32);

    // Each is what storing one as the other says
    const auto [type, from, holds]{GENERATE(table<std::string_view, std::string_view, bool>({
        {"u32", "u8", true},
        {"u8", "u32", false},
        {"i32", "u32", false},
        {"i64", "u32", true},
        {"f64", "f32", true},
        {"f32", "f64", false},
        {"u8", "u8", true},
        {"u8", "comptime_int", true},
        {"bool", "u8", false},
        {"[]u8", "[:0]u8", true},
        {"[:0]u8", "[]u8", false},
        {"[]u8", "[]mut u8", true},
        {"[]mut u8", "[]u8", false},
        {"^u8", "^mut u8", true},
        {"Meters", "Meters", true},
        {"Meters", "&Meters", true},
        {"Feet", "Meters", false},
        {"builtin.Option(u8)", "u8", true},
        {"builtin.Result(u8, Odd)", "u8", true},
        {"builtin.Result(u8, Odd)", "Odd", false},
        {"u8", "builtin.Option(u8)", false},
        {"void", "void", true},
        {"[1][]mut u8", "[1][]u8", false},
        {"[1][]u8", "[1][]mut u8", true},
    }))};
    CAPTURE(type, from);
    CHECK(implements(type, fmt::format("From({})", from)) == holds);
    const auto stored{helpers::raised(
        fmt::format(
            "{}\npub const kept = fn(x: {}): {} {{ return x; }}; pub const main = fn(): i32 "
            "{{ let g = kept; _ = g; return 0; }};",
            LENGTHS,
            from,
            type),
        sema::error::RETURN_TYPE_MISMATCH)};
    // One only compile time has can't be a parameter to store
    if (from != "comptime_int") { CHECK(stored == !holds); }
}

TEST_CASE("Only `From` and `TryFrom` are written, and only where they say something") {
    CHECK(raises("impl builtin.Into(Feet) for Meters { pub const into = fn(self): Feet { return .{ "
                 ".v = self.v }; }; } pub const main = fn(): i32 { return 0; };",
                 sema::error::ILLEGAL_CONVERSION_IMPL));
    CHECK(
        raises("impl builtin.TryInto(Feet) for Meters { pub const Error = Odd; pub const try_into "
               "= fn(self): builtin.Result(Feet, Odd) { return .err(.odd); }; } pub const main = "
               "fn(): i32 { return 0; };",
               sema::error::ILLEGAL_CONVERSION_IMPL));
    CHECK(raises("impl builtin.From(u8) for u32 { pub const from = fn(x: u8): u32 { return x; }; } "
                 "pub const main = fn(): i32 { return 0; };",
                 sema::error::ILLEGAL_CONVERSION_IMPL));
    CHECK(raises("impl builtin.From(Meters) for Meters { pub const from = fn(x: Meters): Meters { "
                 "return x; }; } pub const main = fn(): i32 { return 0; };",
                 sema::error::ILLEGAL_CONVERSION_IMPL));
    CHECK(
        raises("impl builtin.Coerces(Feet) for Meters {} pub const main = fn(): i32 { return 0; };",
               sema::error::ILLEGAL_CONVERSION_IMPL));
}

TEST_CASE("An impl may be where a type its interface is made from is") {
    CHECK(run(R"(
        impl builtin.From(Feet) for u32 {
            pub const from = fn(f: Feet): u32 { return @intCast(f.v); };
        }
        impl builtin.From([]Feet) for i64 { pub const from = fn(f: []Feet): i64 { return @intCast(f.len); }; }
        pub const main = fn(): i32 {
            let n: u32 = .from(Feet{ .v = 4 });
            let all: [3]Feet = .{ .{ .v = 1 }, .{ .v = 1 }, .{ .v = 1 } };
            return @intCast(n * 10) + @as(i32, @intCast(i64.from(all[0..])));
        };
    )") == 43);
    // Neither type is this module's, and an impl for every type isn't one type's to give
    CHECK(raises(
        "impl builtin.From(bool) for u32 { pub const from = fn(b: bool): u32 { return "
        "@intFromBool(b); }; } pub const main = fn(): i32 { return @intCast(u32.from(true)); };",
        sema::error::ORPHAN_IMPL));
    CHECK(raises(
        "impl(T: type) builtin.From(Feet) for T { pub const from = fn(f: Feet): T { _ = f; "
        "return undefined; }; } pub const main = fn(): i32 { let x: bool = .from(Feet{ .v = 1 "
        "}); return @intFromBool(x); };",
        sema::error::ORPHAN_IMPL));
}

TEST_CASE("A program's own interface comes before one every type meets") {
    CHECK(run(R"(
        const Into = fn(comptime T: type): type { return interface { pub const into = fn(self): T; }; };
        impl(S: type) Into(i32) for S where (S == Feet) { pub const into = fn(self): i32 { return self.v + 1; }; }
        pub const main = fn(): i32 { let n: i32 = Feet{ .v = 6 }.into(); return n; };
    )") == 7);
}

TEST_CASE("A converted value may borrow what it was made from, with nothing said") {
    const auto with{[](std::string_view main) { return std::string{VIEWS} + std::string{main}; }};
    CHECK(helpers::compile_and_run(with(R"(
        const conv = fn(comptime T: type, v: []u8): T where T: builtin.From([]u8) { return T.from(v); };
        const given = fn(comptime S: type, comptime T: type, v: S): T where T: builtin.From(S) { return v.into(); };
        pub const main = fn(): i32 {
            let s: []u8 = "abc";
            let v: View = s.into();
            let w = View.from(s);
            let x = conv(View, s);
            let y = given([]u8, View, s);
            return @intCast(v.s.len + w.s.len + x.s.len + y.s.len + conv(Own, s).n);
        };
    )")) == 15);

    // Each of these keeps a view of `b` past its end
    const std::string_view made{GENERATE(
        "View.from(s)", "s.into()", "conv(View, s)", "given([]u8, View, s)", "s.try_into()!")};
    const auto             kept{[&](std::string_view type, std::string_view value) {
        return with(fmt::format(R"(
            const conv = fn(comptime T: type, v: []u8): T where T: builtin.From([]u8) {{ return T.from(v); }};
            const given = fn(comptime S: type, comptime T: type, v: S): T where T: builtin.From(S) {{ return v.into(); }};
            pub const main = fn(): i32 {{
                let start: []u8 = "";
                let mut out = {0}.from(start);
                {{
                    let mut b: [2]u8 = .{{ 1, 2 }};
                    b[0] = 3;
                    let s: []u8 = b[0..];
                    let made: {0} = {1};
                    out = made;
                }}
                return @intCast(out.s[0]);
            }};
        )",
                                type,
                                value));
    }};
    CAPTURE(made);
    CHECK(helpers::raised(kept("View", made), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("What owns what it was made from borrows nothing") {
    CHECK(helpers::type_check_diags(std::string{VIEWS} + R"(
        pub const main = fn(): i32 {
            let mut out: Own = .{ .n = 0 };
            { let mut b: [2]u8 = .{ 1, 2 }; b[0] = 3; let s: []u8 = b[0..]; out = s.into(); }
            return @intCast(out.n);
        };
    )")
              .codes.empty());
}

TEST_CASE("A bound that names a region says which argument is borrowed") {
    constexpr std::string_view pick{R"(
        const first = fn<'a>(comptime T: type, v: []'a u8, w: []u8): T where T: builtin.From([]'a u8) {
            _ = w;
            return T.from(v);
        };
    )"};
    const auto                 kept{[&](std::string_view args) {
        return std::string{VIEWS} + std::string{pick} +
               fmt::format(R"(
            pub const main = fn(): i32 {{
                let long: []u8 = "abc";
                let mut out = View.from(long);
                {{ let mut b: [2]u8 = .{{ 1, 2 }}; b[0] = 3; let s: []u8 = b[0..]; out = first(View, {}); }}
                return @intCast(out.s[0]);
            }};
        )",
                           args);
    }};
    CHECK(helpers::raised(kept("s, long"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::type_check_diags(kept("long, s")).codes.empty());
}

TEST_CASE("A bound that names a region says nothing of what another bound borrows") {
    CHECK(helpers::compile_and_run(std::string{VIEWS} + R"(
        const Tag = fn(comptime S: type): type {
            return interface { pub const tag = fn(s: S): i32; };
        };
        impl<'a> Tag([]'a u8) for View { pub const tag = fn(s: []'a u8): i32 { return @intCast(s.len); }; }
        const make = fn<'a>(comptime T: type, v: []u8, w: []'a u8): T
            where T: builtin.From([]u8) + Tag([]'a u8)
        { _ = T.tag(w); return T.from(v); };
        pub const main = fn(): i32 { return make(View, "abc", "d").s[0]; };
    )") == 'a');
}

TEST_CASE("Only what is written stays apart from what already converts") {
    constexpr std::string_view box{
        "const Box = fn(comptime T: type): type { return struct { v: T }; };"};
    CHECK(helpers::raised(std::string{box} + R"(
        impl(T: type) builtin.From(Box(T)) for Box(T) {
            pub const from = fn(b: Box(T)): Box(T) { return b; };
        }
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::ILLEGAL_CONVERSION_IMPL));

    // One for every type isn't for the type itself, which needs none
    CHECK(helpers::compile_and_run(R"(
        const Size = struct { n: usize };
        impl(T: type) builtin.From(T) for Size {
            pub const from = fn(v: T): Size { _ = v; return .{ .n = @sizeOf(T) }; };
        }
        pub const main = fn(): i32 {
            let four = Size.from(@as(u32, 9));
            let same = Size.from(four);
            return @intCast(four.n * 10 + same.n);
        };
    )") == 44);
}

TEST_CASE("An interface of a program's own hides `into` only for the types it is for") {
    CHECK(helpers::compile_and_run(R"(
        const Feet = struct { v: u32 };
        const UserInto = fn(comptime T: type): type { return interface { pub const into = fn(self): T; }; };
        impl(S: type, T: type) UserInto(T) for S where (S == Feet) {
            pub const into = fn(self): T { return @intCast(self.v * 2); };
        }
        pub const main = fn(): i32 {
            let n: u8 = 1;
            let wide: u32 = n.into();
            let feet: Feet = .{ .v = 4 };
            let own: i32 = feet.into();
            return @intCast(i32, wide) * 10 + own;
        };
    )") == 18);
}

TEST_CASE("An interface of a program's own is asked before `Into` where both give the type") {
    CHECK(helpers::compile_and_run(R"(
        const UserInto = fn(comptime T: type): type { return interface { pub const into = fn(self): T; }; };
        impl UserInto(u32) for u8 { pub const into = fn(self): u32 { return self * 10; }; }
        impl UserInto(bool) for u8 { pub const into = fn(self): bool { return self != 0; }; }
        pub const main = fn(): i32 {
            let n: u8 = 4;
            let own: u32 = n.into();
            let some: bool = n.into();
            let std_gives: u64 = n.into();
            return @intCast(own + std_gives + @intFromBool(some));
        };
    )") == 45);
}

TEST_CASE("A bound that promises a view to read doesn't promise one to write") {
    const auto given{[](std::string_view wanted) {
        return fmt::format(R"(
            const f = fn(comptime S: type, s: S): usize where S: builtin.Coerces([]u8) {{
                let view: {} = move s;
                return view.len;
            }};
            pub const main = fn(): i32 {{ let s: []u8 = "ab"; return @intCast(f([]u8, s)); }};
        )",
                           wanted);
    }};
    CHECK(helpers::compile_and_run(given("[]u8")) == 2);
    CHECK(helpers::raised(given("[]mut u8"), sema::error::TYPE_MISMATCH));
}

TEST_CASE("An interface that requires `Coerces` holds where the conversion does") {
    const auto program{[](std::string_view type) {
        return fmt::format(
            "const Wide = interface : builtin.Coerces(u32) {{}}; impl Wide for {0} {{}}"
            "const widened = fn(comptime T: type, x: T): u32 where T: Wide {{ return x; }};"
            "pub const main = fn(): i32 {{"
            "return @intFromBool(i32, @implements({0}, Wide)) + @intCast(i32, widened({0}, 2)); "
            "}};",
            type);
    }};
    CHECK(helpers::compile_and_run(program("u8")) == 3);
    CHECK_FALSE(helpers::type_check_diags(program("u64")).codes.empty());
}

TEST_CASE("The conversions every type has may give what borrows from their source") {
    constexpr std::string_view view{R"(
        const View = struct<'r> { s: []'r u8 };
        impl<'a> builtin.From([]'a u8) for View<'a> {
            pub const from = fn(s: []'a u8): View<'a> { return .{ .s = s }; };
        }
    )"};
    const auto [make, use]{GENERATE(table<std::string_view, std::string_view>({
        {"let read: []u8 = s; let v: View = read.try_into()!;", "v.s"},
        {"let read: []u8 = s; let v = View.try_from(read)!;", "v.s"},
        {"let v = ([]u8).from(s);", "v"},
        {"let v: []u8 = s.into();", "v"},
    }))};
    CAPTURE(make);
    CHECK(helpers::compile_and_run(fmt::format("{} pub const main = fn(): i32 {{ let mut own: "
                                               "[3]u8 = .{{ 7, 8, 9 }}; let s: []mut u8 = own[..];"
                                               "{} return {}[0]; }};",
                                               view,
                                               make,
                                               use)) == 7);
    // and is held to it
    CHECK(helpers::raised(
        fmt::format("{} const go = fn(): u8 {{ let mut kept: []u8 = \"a\";"
                    "{{ let mut own: [3]u8 = .{{ 7, 8, 9 }}; let s: []mut u8 = own[..];"
                    "{} kept = {}; }} return kept[0]; }};"
                    "pub const main = fn(): i32 {{ return go(); }};",
                    view,
                    make,
                    use),
        sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A signature names the error of the conversion its bound promises") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { bad };
        const F = enum { worse };
        const A = struct { v: i32 };
        const B = struct { v: i32 };
        impl builtin.TryFrom(i32) for A {
            pub const Error = E;
            pub const try_from = fn(x: i32): builtin.Result(A, E) { return if (x > 0) .ok(.{ .v = x }) else .err(.bad); };
        }
        impl builtin.TryFrom(A) for B {
            pub const Error = F;
            pub const try_from = fn(x: A): builtin.Result(B, F) { return .ok(.{ .v = x.v }); };
        }
        const to = fn(comptime T: type, s: i32): builtin.Result(T, T.Error) where T: builtin.TryFrom(i32) {
            return T.try_from(s);
        };
        const into_b = fn(comptime S: type, s: S): builtin.Result(B, S.Error) where S: builtin.TryInto(B) {
            return s.try_into();
        };
        let mut n: i32 = 7;
        pub const main = fn(): i32 {
            let small = to(u8, n)!;
            let failed: E = match (to(A, 0 - n)) { .ok(|_|) => return 0, .err(|e|) => e };
            return into_b(A, to(A, n)!)!.v + @intCast(i32, small) + @intFromBool(i32, failed == .bad);
        };
    )") == 15);
}

TEST_CASE("A condition picks the conversion that gives a `bool`") {
    CHECK(helpers::compile_and_run(R"(
        const B = struct { v: i32 };
        impl builtin.From(B) for bool { pub const from = fn(b: B): bool { return b.v > 0; }; }
        pub const main = fn(): i32 {
            let yes: B = .{ .v = 1 };
            let no: B = .{ .v = 0 };
            let mut r: i32 = 0;
            if (yes.into()) r += 1;
            while (no.into()) { r += 10; }
            if (!no.into()) r += 2;
            return r;
        };
    )") == 3);
}

TEST_CASE("A literal that names its fields fits no array or vector") {
    const std::string_view other{GENERATE("[2]i32", "@Vector(2, i32)")};
    CAPTURE(other);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const A = struct {{ v: i32 }};
        const P = struct {{ a: i32, b: i32 }};
        impl builtin.From(P) for A {{ pub const from = fn(p: P): A {{ return .{{ .v = p.a * 10 + p.b }}; }}; }}
        impl builtin.From({0}) for A {{ pub const from = fn(p: {0}): A {{ return .{{ .v = p[0] }}; }}; }}
        pub const main = fn(): i32 {{ return A.from(.{{ .a = 1, .b = 2 }}).v + A.from(.{{ 3, 4 }}).v; }};
    )",
                                               other)) == 15);
}

TEST_CASE("An impl for a type made by asking what compiles leaves the type as it was") {
    CHECK(helpers::compile_and_run(R"(
        const I = interface { pub const code = fn(&self): i32; };
        const sizeless = fn(comptime T: type): bool { return !@compiles({ _ = @sizeOf(T); }); };
        const Box = fn(comptime T: type): type {
            if (sizeless(T)) { return struct { p: ^T, extra: i32 }; }
            return struct { p: ^T };
        };
        const W = struct { v: i32 };
        impl builtin.From(Box(dyn I)) for W {
            pub const from = fn(b: Box(dyn I)): W { return .{ .v = b.extra }; };
        }
        const Low = struct { v: i32 };
        impl I for Low { pub const code = fn(&self): i32 { return self.v; }; }
        pub const main = fn(): i32 {
            let mut l: Low = .{ .v = 4 };
            let b: Box(dyn I) = .{ .p = ^mut l, .extra = 3 };
            return b.p.code() + W.from(b).v;
        };
    )") == 7);
}

TEST_CASE("A conversion that copies its source is held to nothing of it") {
    const std::string_view make{
        GENERATE("Own.from(s)", "Own.try_from(s)!", "s.into()", "s.try_into()!")};
    CAPTURE(make);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Pool = struct {{ used: usize }};
        const Alloc = struct<'p> {{ pool: &'p mut Pool }};
        const Own = struct {{ first: u8, size: usize }};
        impl<'a> builtin.From([]'a u8) for Own {{
            pub const from = fn(s: []'a u8): Own {{ return .{{ .first = s[0], .size = s.len }}; }};
        }}
        const go = fn(): Own {{ let b = [_]u8{{ 5, 2 }}; let s: []u8 = b[..]; let r: Own = {}; return r; }};
        pub const main = fn(): i32 {{ let o = go(); return o.first + @intCast(i32, o.size); }};
    )",
                                               make)) == 7);
}

TEST_CASE("A type written in a signature goes by the bounds of the function it is of") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { const Unit: type; pub const size = fn(&self): i32; };
        impl Size for i32 { pub const Unit = u8; pub const size = fn(&self): i32 { return self; }; }
        impl Size for u8 { pub const Unit = u16; pub const size = fn(&self): i32 { return 2; }; }
        const held = fn(comptime T: type, x: T): struct { v: T, u: T.Unit, pub const all = fn(&self): i32 {
            return self.v.size() + self.u; }; } where T: Size { return .{ .v = x, .u = 1 }; };
        pub const main = fn(): i32 { return held(i32, 4).all() * 10 + held(u8, 9).all(); };
    )") == 53);
}

} // namespace ghoti::tests
