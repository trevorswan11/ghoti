#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// A thread that may outlive its caller, and a scope that joins the ones it starts
constexpr std::string_view PRELUDE{R"(
const spawn = fn(f: impl Fn(): auto, n: u32 = 0): void where @TypeOf(f): 'static { _ = f; _ = n; };
const Handle = fn<'s>(comptime R: type): type {
    return struct { at: ^R, pub const join = fn(self): void { _ = self; }; };
};
const Scope = struct<'env> {
    at: ^i32,
    pub const spawn = fn<'s>(&'s mut self, f: impl Fn(): auto, n: u32 = 0): Handle<'s>(i32) where
        @TypeOf(f): 'env { _ = f; _ = n; return .{ .at = nullptr }; };
};
const scope = fn<'env>(
    body: impl Fn<'s>(s: &'s mut Scope<'env>): auto,
): @typeInfo(@TypeOf(body)).function.return_type {
    let mut s: Scope = .{ .at = nullptr };
    return body(&mut s);
};
let GLOBAL: i32 = 1;
)"};

[[nodiscard]] auto raised(std::string_view source) -> std::vector<error> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    const auto         found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
    std::vector<error> codes;
    for (const auto& reported : found.errors) { codes.emplace_back(reported.get_error()); }
    return codes;
}

auto refused(std::string_view body, error expected = error::UNDECLARED_OUTLIVES) -> void {
    CAPTURE(body);
    CHECK(raised(fmt::format("pub const test_body = fn(p: &i32): void {{ _ = p; {} }};", body)) ==
          std::vector{expected});
}

auto accepted(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(raised(fmt::format("pub const test_body = fn(p: &i32): void {{ _ = p; {} }};", body))
              .empty());
}

} // namespace

TEST_CASE("A `'static` bound takes what lives as long as the program") {
    accepted("spawn(fn(): void {});");
    accepted("let at = &GLOBAL; let name: []u8 = \"worker\"; "
             "spawn(fn(): void |at, name| { _ = at; _ = name; });");
    accepted("let n = 1i32; spawn(fn(): void |n| { _ = n; });");
    refused("let n = 1i32; spawn(fn(): void |&n| { _ = n; });");
    refused("let n = 1i32; let at = &n; spawn(fn(): void |at| { _ = at; });");
    refused("spawn(fn(): void |p| { _ = p; });");
    // With the default written, which no wrapper stands in for
    refused("let n = 1i32; spawn(fn(): void |&n| { _ = n; }, 2);");
}

TEST_CASE("A function handing a parameter on asks for what the next one does") {
    const auto wraps{[](std::string_view signature) {
        return raised(fmt::format("const go = fn{} {{ spawn(g); }}; "
                                  "pub const run = fn(): void {{ go(fn(): void |at = &GLOBAL| {{ _ "
                                  "= at; }}); }};",
                                  signature));
    }};
    CHECK(wraps("(g: impl Fn(): void): void") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(wraps("(g: impl Fn(): void): void where @TypeOf(g): 'static").empty());
    CHECK(wraps("(g: impl (Fn(): void + 'static)): void").empty());
}

TEST_CASE("A bound on a type parameter holds for all that a value of it borrows") {
    constexpr std::string_view KEEP{"const keep = fn(comptime T: type, v: T): void where T: "
                                    "'static { _ = v; }; "};
    CHECK(raised(fmt::format("{}pub const run = fn(x: &i32): void {{ keep(&i32, x); }};", KEEP)) ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(
        raised(fmt::format("{}pub const run = fn(): void {{ keep(&i32, &GLOBAL); keep(i32, 1); }};",
                           KEEP))
            .empty());
    // As a method of the type that holds it
    constexpr std::string_view BOX{"const Box = fn(comptime T: type): type { return struct { v: T, "
                                   "pub const send = fn(self): void where T: 'static { _ = self; "
                                   "}; }; }; "};
    CHECK(raised(
              fmt::format("{}pub const run = fn(x: &i32): void {{ let b: Box(i32) = .{{ .v = 1 }}; "
                          "_ = &b; _ = x; }};",
                          BOX))
              .empty());
    CHECK(
        raised(fmt::format("{}const W = struct<'w> {{ at: &'w i32 }}; pub const run = fn(x: &i32): "
                           "void {{ let b = Box(W){{ .v = .{{ .at = x }} }}; b.send(); }};",
                           BOX)) == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A scope's threads borrow what is declared outside it") {
    accepted("let mut n = 0i32; scope(fn(s: &mut Scope): void |&mut n| { "
             "_ = s.spawn(fn(): void |&mut n| { n += 1; }); });");
    refused("scope(fn(s: &mut Scope): void { let mut n = 0i32; "
            "_ = s.spawn(fn(): void |&mut n| { n += 1; }); });",
            error::BORROW_OUTLIVED);
    refused("scope(fn(s: &mut Scope): void { let mut n = 0i32; "
            "_ = s.spawn(fn(): void |&mut n| { n += 1; }, 3); });",
            error::BORROW_OUTLIVED);
}

TEST_CASE("What is lent for one call doesn't leave it") {
    // By the result, by a capture, and by what a capture holds
    refused("_ = scope(fn(s: &mut Scope): Handle(i32) { return s.spawn(fn(): void {}); });",
            error::BORROW_OUTLIVED);
    refused("let mut kept: builtin.Option(Handle(i32)) = .none; "
            "scope(fn(s: &mut Scope): void |&mut kept| { kept = .some(s.spawn(fn(): void {})); });",
            error::BORROW_OUTLIVED);
    accepted("scope(fn(s: &mut Scope): void { let t = s.spawn(fn(): void {}); t.join(); });");
    // The result borrows from elsewhere, which a closure has no way to write
    accepted("let text: []u8 = \"ab\"; "
             "let got = scope(fn(s: &mut Scope): []u8 |text| { _ = s; return text; }); _ = got;");
}

TEST_CASE("A closure called here keeps what its arguments borrow in what it captured") {
    constexpr std::string_view SET{
        "let mut best: []u8 = \"\"; let set = fn(x: []u8): void |&mut best| { best = x; }; "};
    refused(fmt::format("{}{{ let b: [2]u8 = \"ab\"; set(b[..]); }} let c = best; _ = c;", SET),
            error::BORROW_OUTLIVED);
    accepted(fmt::format("{}let b: [2]u8 = \"ab\"; set(b[..]); let c = best; _ = c;", SET));
    // Lent anew for each call, it can't be kept whoever makes the call
    refused("let mut best: builtin.Option(&i32) = .none; "
            "each(fn(x: &i32): void |&mut best| { best = .some(x); }); _ = best; };"
            "const each = fn(g: impl Fn(x: &i32): void): void { let n = 1i32; g(&n);",
            error::BORROW_OUTLIVED);
    // A local of the closure itself is gone sooner still
    refused(
        "let mut best: builtin.Option(&i32) = .none; "
        "let set = fn(): void |&mut best| { let n = 1i32; best = .some(&n); }; set(); _ = best;",
        error::BORROW_OUTLIVED);
}

TEST_CASE("`: impl (I + 'a)` says what the result borrows") {
    constexpr std::string_view SHOW{"const Show = interface { pub const show = fn(&self): i32; }; "
                                    "const V = struct<'v> { at: &'v i32 }; "
                                    "impl Show for V { pub const show = fn(&self): i32 { return "
                                    "*self.at; }; } "};
    const auto                 of{[&](std::string_view result) {
        return raised(
            fmt::format("{}pub const run = fn<'a, 'b>(x: &'a i32, y: &'b i32): impl (Show "
                        "+ 'a) {{ _ = x; _ = y; return V{{ .at = {} }}; }};",
                        SHOW,
                        result));
    }};
    CHECK(of("x").empty());
    CHECK(of("y") == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A constructor may bound what its type parameter borrows") {
    const auto gives{[](std::string_view bound) {
        return raised(fmt::format(
            "const Items = fn<'m>(comptime R: type): type{} {{ return struct {{ at: R, "
            "pub const next = fn(&mut self): &'m i32 {{ return self.at; }}; }}; }}; "
            "pub const run = fn(x: &i32): &i32 {{ let mut it: Items(&i32) = .{{ .at = x }}; "
            "return it.next(); }};",
            bound));
    }};
    CHECK(gives(" where R: 'm").empty());
    CHECK(gives("") == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A function given may give back only what its bound's result names") {
    const auto [use, accepted]{GENERATE(table<std::string_view, bool>({
        {"each(fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; return x; })", true},
        {"each(fn(x: &i32, y: &i32): &i32 { _ = y; return x; })", true},
        {"each(fn(x: &i32, y: &i32): &i32 { _ = x; return y; })", false},
        {"unnamed(fn(x: &i32, y: &i32): &i32 { _ = x; return y; })", true},
    }))};
    CAPTURE(use);
    const auto codes{raised(fmt::format(R"(
const each = fn(f: impl Fn<'a>(x: &'a i32, y: &i32): &'a i32): i32 {{ return *f(&3, &4); }};
const unnamed = fn(f: impl Fn(x: &i32, y: &i32): &i32): i32 {{ return *f(&3, &4); }};
pub const main = fn(): i32 {{ return {}; }};
)",
                                        use))};
    CHECK(codes == (accepted ? std::vector<error>{} : std::vector{error::BORROW_OUTLIVED}));
}

TEST_CASE("A function with a name is held to what its signature lets out of one call") {
    const std::string_view declared{
        "const each = fn(g: impl Fn<'s>(x: &'s i32): auto): void { let n = 5i32; _ = g(&n); }; "
        "const id = fn(x: &i32): &i32 { return x; }; const see = fn(x: &i32): i32 { return *x; }; "
        "const lasting = fn(x: &i32): &'static i32 { _ = x; return &GLOBAL; }; "};
    const auto with{[&](std::string_view use) {
        return raised(fmt::format("{}pub const run = fn(): void {{ {} }};", declared, use));
    }};
    CHECK(with("each(id);") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("let g: fn(x: &i32): &i32 = id; each(g);") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("each(see);").empty());
    CHECK(with("each(lasting);").empty());
    CHECK(raised("const start = fn(s: &mut Scope): Handle(i32) { return s.spawn(fn(): void {}); }; "
                 "pub const run = fn(): void { scope(start).join(); };") ==
          std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("Any region of an argument may be the one lent for a call") {
    const auto given{[](std::string_view body) {
        return raised(fmt::format(
            "const Two = struct<'a, 'b> {{ a: &'a i32, b: &'b i32 }}; const each = fn<'e>(e: &'e "
            "i32, g: impl Fn<'s>(x: Two<'e, 's>): &'e i32): &'e i32 {{ let n = 5i32; return g(.{{ "
            ".a = e, .b = &n }}); }}; pub const run = fn(k: &i32): i32 {{ return *each(k, fn(x: "
            "Two): &i32 {{ return {}; }}); }};",
            body));
    }};
    CHECK(given("x.a").empty());
    CHECK(given("x.b") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A closure may put one thing it captured in another") {
    CHECK(raised("const Kept = union<'r>(enum) { some: &'r i32, none: void }; pub const run = "
                 "fn(): i32 { let mut best: Kept = .none; { let n = 1i32; let f = fn(): void |&mut "
                 "best, &n| { best = .{ .some = &n }; }; f(); } return match (best) { .some(|v|) "
                 "=> *v, .none => 0, }; };") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A default that gives an earlier argument on keeps what that one borrows") {
    const auto with{[](std::string_view call) {
        return raised(fmt::format(
            "const Kept = struct<'r> {{ at: &'r i32 }}; "
            "const pick = fn<'a, 'b>(x: &'a i32, y: &'b i32 = x): &'b i32 {{ _ = x; return y; }}; "
            "pub const run = fn(k: &i32): i32 {{ let mut r: Kept = .{{ .at = k }}; {{ let n = "
            "1i32; r = .{{ .at = {} }}; }} return *r.at; }};",
            call));
    }};
    CHECK(with("pick(&n)") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pick(&n, &n)") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pick(&n, k)").empty());
}

TEST_CASE("A region that only a bound names is as good as one written in its place") {
    const auto with{[](std::string_view signature) {
        return raised(fmt::format("const st = fn{}: void {{ g(); }}; pub const run = fn(): void {{ "
                                  "let n = 1i32; st(fn(): void |&n| {{ _ = n; }}); }};",
                                  signature));
    }};
    CHECK(with("(g: impl (Fn(): void + 'static))") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("<'a: 'static>(g: impl (Fn(): void + 'a))") ==
          std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("What a type parameter alone says a result owns came from the allocator given (#1824)") {
    constexpr std::string_view MAKERS{R"(
@[allocator] const Alloc = struct<'r> { at: &'r i32 };
const Owner = struct { mem: ^i32, from: Alloc<'self> };
const Make = interface { pub const make = fn(a: Alloc): @This(); };
impl Make for Owner { pub const make = fn(a: Alloc): Owner { return .{ .mem = nullptr, .from = a }; }; }
let GLOBAL: i32 = 1;
const see = fn(o: &Owner): void { _ = o; };
const N = struct { n: i32, pub const build = fn(self, comptime C: type, a: Alloc): C where C: Make {
    return C.make(a);
}; };
)"};
    const auto                 found{[&](std::string_view body) {
        mod::memory_loader loader;
        loader.add(
            helpers::TEST_FILENAME,
            fmt::format("{}pub const test_body = fn(): void {{ let n: N = .{{ .n = 1 }}; {} }};\n",
                        MAKERS,
                        body));
        return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {}).errors.size();
    }};
    CHECK(found("let x: i32 = 1; let o = n.build(Owner, .{ .at = &x }); see(&o);") == 0);
    // The result can't outlive what the allocator borrows
    CHECK(found("let mut o = n.build(Owner, .{ .at = &GLOBAL }); "
                "{ let x: i32 = 1; o = n.build(Owner, .{ .at = &x }); } see(&o);") == 1);
}

TEST_CASE("An item of a type parameter borrows what the parameter does, not who gives it") {
    constexpr std::string_view STEPS{R"(
const Step = interface { Item: type; pub const step = fn(&mut self): @This().Item; };
const Refs = struct<'r> { all: []'r i32 };
impl<'r> Step for Refs<'r> { const Item = &'r i32; pub const step = fn(&mut self): &'r i32 { return &self.all[0]; }; }
const Around = fn(comptime I: type): type { return struct { inner: I,
    pub const go = fn(&mut self): I.Item { return self.inner.step(); };
}; };
pub const good = fn(xs: []i32): i32 {
    let r = blk: { let mut a: Around(Refs) = .{ .inner = .{ .all = xs } }; break :blk a.go(); };
    return *r;
};
)"};
    const auto                 found{[&](std::string_view more) {
        mod::memory_loader loader;
        loader.add(helpers::TEST_FILENAME, fmt::format("{}{}", STEPS, more));
        return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {}).errors.size();
    }};
    CHECK(found("") == 0);
    CHECK(found(R"(
pub const bad = fn(): i32 {
    let r = blk: {
        let xs: [2]i32 = .{ 1, 2 };
        let mut a: Around(Refs) = .{ .inner = .{ .all = xs[..] } };
        break :blk a.go();
    };
    return *r;
};
)") == 1);
}

TEST_CASE("A type parameter's value made by its bound may borrow what the arguments do") {
    constexpr std::string_view MAKES{R"(
const Make = interface { pub const make = fn(s: []i32): @This(); };
const View = struct<'v> { s: []'v i32 };
impl<'v> Make for View<'v> {
    pub const make = fn(s: []'v i32): View<'v> { return .{ .s = s }; };
}
const made = fn(comptime T: type, s: []i32): T where T: Make { return T.make(s); };
const Source = struct<'s> { s: []'s i32,
    pub const into = fn(self, comptime T: type): T where T: Make { return T.make(self.s); };
};
)"};
    const auto                 found{[&](std::string_view expr) {
        return raised(fmt::format(R"({}
pub const good = fn(xs: []i32): i32 {{ let v = {}; return v.s[0]; }};
pub const bad = fn(): i32 {{
    let v = blk: {{ let ys: [2]i32 = .{{ 1, 2 }}; let xs: []i32 = ys[..]; break :blk {}; }};
    return v.s[0];
}};
)",
                                  MAKES,
                                  expr,
                                  expr));
    }};
    CHECK(found("made(View, xs)") == std::vector{error::BORROW_OUTLIVED});
    CHECK(found("(Source{ .s = xs }).into(View)") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A type's own parameter, however it is bounded, holds nothing of what a maker takes") {
    CHECK(raised(R"(
const Key = interface { pub const hash = fn(&self): u32; };
impl Key for []i32 { pub const hash = fn(&self): u32 { return @intCast(self.len); }; }
const Pool = struct<'p> { at: &'p i32 };
const Map = fn<'p>(comptime K: type): type where K: Key + builtin.Copy {
    return struct { pool: Pool<'p>, key: builtin.Option(K) = .none,
        pub const new = fn(pool: Pool<'p>): @This() { return .{ .pool = pool }; };
        pub const first = fn(&self): K { return self.key!; };
    };
};
pub const outlives_pool = fn<'x>(s: []'x i32): []'x i32 {
    let at: i32 = 1;
    let mut m: Map([]'x i32) = .new(.{ .at = &at });
    m.key = .some(s);
    return m.first();
};
)")
              .empty());
}

TEST_CASE("An alias of a type constructor says what the type it gives does") {
    constexpr std::string_view ALIASED{R"(
const Out = fn(comptime T: type, comptime E: type): type { return struct { v: T, e: E }; };
const Res = fn(comptime T: type): type { return Out(T, u32); };
const Items = fn(comptime T: type): type { return Res([]T); };
const wrap = fn(comptime T: type, v: T): Res(T) { return .{ .v = v, .e = 0 }; };
const items = fn(v: []i32): Items(i32) { return .{ .v = v, .e = 0 }; };
)"};
    const auto                 errors{[&](std::string_view made) {
        return raised(fmt::format(R"({}
pub const good = fn(xs: []i32): i32 {{ let o = {}; return o.v[0]; }};
pub const bad = fn(): i32 {{
    let o = blk: {{ let ys: [2]i32 = .{{ 1, 2 }}; let xs: []i32 = ys[..]; break :blk {}; }};
    return o.v[0];
}};
)",
                                  ALIASED,
                                  made,
                                  made));
    }};
    CHECK(errors("wrap([]i32, xs)") == std::vector{error::BORROW_OUTLIVED});
    CHECK(errors("items(xs)") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("An alias read for its regions may choose, call itself, or name its own type") {
    const auto source{GENERATE(as<std::string_view>{},
                               // Which `return` is taken isn't known where the signature is read
                               R"(
const Out = fn(comptime T: type, comptime E: type): type { return struct { v: T, e: E }; };
const P = fn(comptime A: type, comptime B: type, comptime flip: bool): type {
    if (flip) { return Out(B, A); }
    return Out(A, B);
};
const mk = fn(a: []i32, b: []'static i32): P([]i32, []'static i32, true) {
    return .{ .v = b, .e = a };
};
pub const go = fn(xs: []i32): i32 { return mk(xs, &.{ 1 }).v[0]; };
)",
                               R"(
const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
const Nest = fn(comptime T: type, comptime n: usize): type {
    if (n == 0) { return Pair(T, u8); }
    return Nest(T, n - 1);
};
const mk = fn(v: []i32): Nest([]i32, 2) { return .{ .a = v, .b = 0 }; };
pub const go = fn(xs: []i32): i32 { return mk(xs).a[0]; };
)",
                               // A region of the alias itself is left out like any other
                               R"(
const View = fn<'v>(comptime T: type): type { return struct { s: []'v T }; };
const Res = fn<'a>(comptime T: type): type { return View<'a>(T); };
const mk = fn(v: []i32): Res(i32) { return .{ .s = v }; };
pub const go = fn(xs: []i32): i32 { return mk(xs).s[0]; };
)",
                               R"(
const Out = fn(comptime T: type, comptime E: type): type { return struct { v: T, e: E }; };
const B = struct<'p> { s: []'p i32,
    const Res = fn(comptime T: type): type { return Out(T, B); };
    pub const get = fn(&self, n: i32): Res(i32) { return .{ .v = n, .e = .{ .s = self.s } }; };
};
pub const go = fn(xs: []i32): i32 {
    let r = blk: { let b: B = .{ .s = xs }; break :blk b.get(1); };
    return r.e.s[0];
};
)")};
    CAPTURE(source);
    CHECK(raised(source).empty());
}

TEST_CASE("A closure gives what it is given, whatever else it captured") {
    CHECK(raised(R"(
const Row = struct { id: i32 };
const over = fn(rows: []Row, f: auto): builtin.Option(&Row) {
    for (rows) |&row| { if (f(row)) |found| return .some(found); }
    return .none;
};
pub const go = fn(rows: []Row, k: i32): i32 {
    let found = over(rows, fn(r: &Row): builtin.Option(&Row) |k| {
        return if (r.id == k) .some(r) else .none;
    });
    return if (found) |r| r.id else 0;
};
)")
              .empty());
}

TEST_CASE("Two `auto` parameters share what they hold of one type") {
    constexpr std::string_view KEEPS{R"(
const Out = fn(comptime T: type): type { return struct { v: T, n: usize = 0 }; };
const One = fn(comptime T: type): type { return struct { x: T }; };
const put = fn(from: auto, into: &mut auto): void { into.v = from.x; };
)"};
    CHECK(raised(fmt::format("{}{}", KEEPS, R"(
pub const go = fn(s: []i32): i32 {
    let mut out: Out([]i32) = .{ .v = s };
    let one: One([]i32) = .{ .x = s };
    put(one, &mut out);
    return out.v[0];
};
)"))
              .empty());
    // So the caller sees what may be there
    CHECK(raised(fmt::format("{}{}", KEEPS, R"(
pub const go = fn(s: []i32): i32 {
    let mut out: Out([]i32) = .{ .v = s };
    {
        let xs = [_]i32{ 1 };
        let one: One([]i32) = .{ .x = xs[..] };
        put(one, &mut out);
    }
    return out.v[0];
};
)")) == std::vector{sema::error::BORROW_OUTLIVED});
}

TEST_CASE("A field whose type is computed from a type argument holds what that one does") {
    constexpr std::string_view WALKS{R"(
const Walk = fn<'r>(comptime R: type): type where R: 'r {
    const T = @typeInfo(R).reference.child;
    return struct {
        rest: []'r T,
        pub const next = fn(&mut self): builtin.Option(&'r T) {
            return if (self.rest.len > 0) .some(&self.rest[0]) else .none;
        };
    };
};
)"};
    const auto [body, outlives]{GENERATE(table<std::string_view, bool>({
        // The items are of `xs`, though what they borrow isn't
        {"let r = blk: { let xs = [_][]i32{ s }; let mut w: Walk(&[]i32) = .{ .rest = xs[..] }; "
         "break :blk *w.next().unwrap(); };",
         false},
        {"let r = blk: { let n = [_]i32{ 1 }; let xs = [_][]i32{ n[..] }; "
         "let mut w: Walk(&[]i32) = .{ .rest = xs[..] }; break :blk *w.next().unwrap(); };",
         true},
    }))};
    CAPTURE(body);
    const auto found{raised(
        fmt::format("{}pub const go = fn(s: []i32): i32 {{ {} return r[0]; }};\n", WALKS, body))};
    CHECK(found ==
          (outlives ? std::vector{sema::error::BORROW_OUTLIVED} : std::vector<sema::error>{}));
}

TEST_CASE("What a closure captured by value goes when the closure does") {
    const auto [declared, body, gone]{GENERATE(table<std::string_view, std::string_view, bool>({
        {"const dig = fn(): &i32 { let n = 5i32; let f = fn(): &i32 |n| { return &n; }; "
         "return f(); };",
         "return *dig();",
         true},
        {"const run = fn(f: impl Fn(): &i32): &i32 { return f(); };",
         "let n = 5i32; return *run(fn(): &i32 |n| { return &n; });",
         true},
        {"",
         "let r = blk: { let xs = [_]i32{ 5 }; let f = fn(): []i32 |xs| { return xs[..]; }; "
         "break :blk f(); }; return r[0];",
         true},
        // Here it is still there, or was borrowed from further out
        {"", "let n = 5i32; let f = fn(): &i32 |n| { return &n; }; return *f();", false},
        {"",
         "let n = 5i32; let r = blk: { let f = fn(): &i32 |&n| { return &n; }; break :blk f(); }; "
         "return *r;",
         false},
    }))};
    CAPTURE(declared, body);
    const auto found{
        raised(fmt::format("{}\npub const main = fn(): i32 {{ {} }};\n", declared, body))};
    CHECK(found.empty() != gone);
}

TEST_CASE("A function known only by its type may swap what it is given") {
    constexpr std::string_view SWAPS{R"(
const Two = struct<'a, 'b> { a: &'a i32, b: &'b i32 };
const sw = fn<'x>(t: Two<'x, 'x>): Two<'x, 'x> { return .{ .a = t.b, .b = t.a }; };
const Held = struct { g: fn(t: Two): Two };
)"};
    const auto [declared, called, run]{
        GENERATE(table<std::string_view, std::string_view, std::string_view>({
            {"g: auto", "g(t)", "let g: fn(t: Two): Two = sw; return run(g);"},
            {"g: dyn Fn(t: Two): Two", "g(t)", "return run(sw);"},
            {"h: Held", "(h.g)(t)", "return run(.{ .g = sw });"},
        }))};
    CAPTURE(declared);
    CHECK(raised(fmt::format(
              "{}const run = fn({}): i32 {{ let o = 1i32; let r = blk: {{ let n = 2i32; "
              "let t: Two = .{{ .a = &o, .b = &n }}; let u = {}; break :blk u.a; }}; "
              "return *r; }};\npub const main = fn(): i32 {{ {} }};\n",
              SWAPS,
              declared,
              called,
              run)) == std::vector{sema::error::BORROW_OUTLIVED});
}

TEST_CASE("A function known only by its type gives back what a reference led to as it was") {
    CHECK(raised(R"(
const Row = struct<'r> { name: []'r i32, n: i32 };
const same = fn(r: &Row): &Row { return r; };
const run = fn(f: auto, xs: []i32): i32 {
    let name = blk: { let row: Row = .{ .name = xs, .n = 1 }; break :blk f(&row).name; };
    return name[0];
};
pub const main = fn(): i32 { let g: fn(r: &Row): &Row = same; return run(g, &.{ 7 }); };
)")
              .empty());
}

TEST_CASE("A closure called through a reference is borrowed from as one called by name") {
    const auto [body, gone]{GENERATE(table<std::string_view, bool>({
        {"let g = blk: { let v = 2i32; let c = fn(x: i32): i32 |v| { return x + v; }; "
         "break :blk &c; }; return g(5);",
         true},
        {"let r = blk: { let n = 5i32; let c = fn(): &i32 |n| { return &n; }; let g = &c; "
         "break :blk g(); }; return *r;",
         true},
        // What it captured by reference outlives the closure itself
        {"let n = 5i32; let r = blk: { let c = fn(): &i32 |&n| { return &n; }; let g = &c; "
         "break :blk g(); }; return *r;",
         false},
    }))};
    CAPTURE(body);
    CHECK(raised(fmt::format("pub const main = fn(): i32 {{ {} }};\n", body)).empty() != gone);
}

} // namespace ghoti::tests
