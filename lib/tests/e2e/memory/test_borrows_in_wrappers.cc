#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// An iterator whose type says that what it gives outlives it, and others made of any iterator
constexpr std::string_view WRAPPERS{R"(
    const Items = fn<'r>(comptime R: type): type where R: 'r { return struct {
        rest: []'r i32,
        pub const next = fn(&mut self): builtin.Option(&'r i32) {
            let rest = self.rest; if (rest.len == 0) return .none;
            self.rest = rest[1..]; return .some(&rest[0]); };
    }; };
    impl(R: type) builtin.Iterator for Items(R) { const Item = R; }
    const Wrap = fn(comptime I: type): type { return struct { inner: I }; };
    impl(I: type) builtin.Iterator for Wrap(I) where I: builtin.Iterator {
        const Item = I.Item;
        pub const next = fn(&mut self): builtin.Option(Item) { return self.inner.next(); };
    }
    const Count = fn(comptime I: type): type { return struct { inner: I, at: i32 }; };
    impl(I: type) builtin.Iterator for Count(I) where I: builtin.Iterator {
        const Item = struct { i32, I.Item };
        pub const next = fn(&mut self): builtin.Option(Item) {
            let x = self.inner.next()?; self.at += 1; return .some(.{ self.at, x }); };
    }
    const Both = fn(comptime A: type, comptime B: type): type {
        return struct { a: A, b: B, is_past: bool = false,
            pub const swap = fn(&mut self): void { let a = self.a; self.a = self.b; self.b = a; };
            pub const copy = fn(&mut self): void { self.a = self.b; };
        }; };
    impl(A: type, B: type) builtin.Iterator for Both(A, B)
        where A: builtin.Iterator, B: builtin.Iterator(Item = A.Item) {
        const Item = A.Item;
        pub const next = fn(&mut self): builtin.Option(Item) {
            if (!self.is_past) { if (self.a.next()) |x| return .some(x); self.is_past = true; }
            return self.b.next(); };
    }
    const Out = fn(comptime T: type): type { return struct { two: T,
        pub const copy = fn(&mut self): void { self.two.copy(); };
        pub const swap = fn(&mut self): void { builtin.mem_swap(&mut self.two.a, &mut self.two.b); };
        pub const apart = fn(&mut self): void { self.two.a = self.two.b; }; }; };
    const items = fn(xs: &[2]i32): Items(&i32) { return .{ .rest = xs[..] }; };
    const wrap = fn(i: auto): Wrap(@TypeOf(i)) { return .{ .inner = i }; };
    const count = fn(i: auto): Count(@TypeOf(i)) { return .{ .inner = i, .at = 0 }; };
    const both = fn(a: auto, b: auto): Both(@TypeOf(a), @TypeOf(b)) { return .{ .a = a, .b = b }; };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let xs = [_]i32{{ 1, 2 }}; let ys = [_]i32{{ 3, 4 }}; _ = &ys;
            {}
        }};
    )",
                       WRAPPERS,
                       body);
}

} // namespace

TEST_CASE("An iterator is wrapped by another whatever its type says of its regions") {
    const auto [made, wanted]{GENERATE(table<std::string_view, u32>({
        {"wrap(items(&xs))", 12},
        {"wrap(wrap(items(&xs)))", 12},
        {"both(items(&xs), items(&ys))", 1'234},
        {"wrap(both(items(&xs), items(&ys)))", 1'234},
        {"both(wrap(items(&xs)), wrap(items(&ys)))", 1'234},
        {"wrap(both(both(items(&xs), items(&xs)), both(items(&ys), items(&ys))))", 12'123'434},
    }))};
    CAPTURE(made);
    CHECK(
        helpers::compile_and_run(program(fmt::format("let mut it = {}; let mut n: i32 = 0;"
                                                     "while (it.next()) |x| {{ n = n * 10 + *x; }}"
                                                     "return if (n == {}) 1 else 0;",
                                                     made,
                                                     wanted))) == 1);
    // One that gives a pair has each half borrow what the item does
    CHECK(helpers::compile_and_run(
              program(fmt::format("let mut it = count({}); let mut n: i32 = 0;"
                                  "while (it.next()) |x| {{ n = n * 10 + *x.1; }}"
                                  "return if (n == {}) 1 else 0;",
                                  made,
                                  wanted))) == 1);
}

TEST_CASE("What a wrapped iterator gives lasts as long as what it walks, not as long as itself") {
    const std::string_view made{GENERATE("wrap(items(&zs))",
                                         "both(items(&xs), items(&zs))",
                                         "both(items(&zs), items(&xs))",
                                         "wrap(both(items(&xs), items(&zs)))")};
    CAPTURE(made);
    CHECK(helpers::raised(
        program(
            fmt::format("let mut kept: builtin.Option(&i32) = .none; {{ let zs = [_]i32{{ 5, 6 }};"
                        "let mut it = {}; kept = it.next(); }} return *kept!;",
                        made)),
        sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(
        program(
            fmt::format("let mut kept: builtin.Option(&i32) = .none; {{ let zs = [_]i32{{ 5, 6 }};"
                        "let mut it = count({}); kept = .some(it.next()!.1); }}"
                        "return *kept!;",
                        made)),
        sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program("let mut kept: builtin.Option(&i32) = .none; { let mut "
                                           "it = wrap(items(&xs)); kept = it.next(); }"
                                           "return *kept!;")) == 1);
}

TEST_CASE("A method that moves a borrow from one field to another is followed") {
    const auto with{[](std::string_view moves) {
        return program(fmt::format("let mut kept = items(&xs); {{ let zs = [_]i32{{ 5, 6 }};"
                                   "let mut two = both(items(&xs), items(&xs)); two.b = items(&zs);"
                                   "let mut out = Out(@TypeOf(two)){{ .two = two }}; _ = &mut out;"
                                   "{} kept = two.a; }}"
                                   "return *kept.next()!;",
                                   moves));
    }};
    CHECK(helpers::raised(with("two.swap();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("two.copy();"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("two.a = two.b;"), sema::error::BORROW_OUTLIVED));
    // Nor is it lost in a struct that holds that one
    CHECK(helpers::raised(with("out.copy(); two.a = out.two.a;"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("out.swap(); two.a = out.two.a;"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("out.apart(); two.a = out.two.a;"), sema::error::BORROW_OUTLIVED));
    // One that moves nothing leaves each where it was
    CHECK(helpers::compile_and_run(with("_ = two.next();")) == 2);
}

TEST_CASE("A field a method gives its own value, or one twice removed, borrows what it was given") {
    const auto with{[](std::string_view moves, std::string_view kept) {
        return fmt::format(R"(
            const Two = struct<'r> {{ a: []'r mut i32, b: []'r mut i32,
                pub const advance = fn(&mut self): void {{ self.a = self.a[1..]; }};
                pub const twice = fn(&mut self): void {{ self.advance(); self.a = self.a; }};
                pub const shift = fn(&mut self): void {{ self.b = self.a; }};
                pub const swap = fn(&mut self): void {{ builtin.mem_swap(&mut self.a, &mut self.b); }};
            }};
            const Outer = struct<'r> {{ q: Two<'r>, z: []'r mut i32,
                pub const shift = fn(&mut self): void {{ self.q.a = self.z; self.q.shift(); }};
            }};
            pub const main = fn(): i32 {{
                let mut xs = [_]i32{{ 1, 2, 3 }}; let mut kept: []i32 = xs[..];
                {{
                    let mut zs = [_]i32{{ 4, 5, 6 }};
                    let mut two: Two = .{{ .a = xs[..], .b = zs[..] }};
                    let mut out: Outer = .{{ .q = .{{ .a = xs[..], .b = xs[..] }}, .z = zs[..] }};
                    _ = &mut two; _ = &mut out;
                    {} kept = {};
                }}
                return kept[0];
            }};
        )",
                           moves,
                           kept);
    }};
    CHECK(helpers::compile_and_run(with("two.advance();", "two.a")) == 2);
    CHECK(helpers::compile_and_run(with("two.twice();", "two.a")) == 2);
    CHECK(helpers::raised(with("two.advance();", "two.b"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("out.shift();", "out.q.b"), sema::error::BORROW_OUTLIVED));
    // Either way around, where `swap` is what moves them
    CHECK(helpers::raised(with("two.swap();", "two.a"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("two.a = zs[..]; two.b = xs[..]; two.swap();", "two.b"),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A region is only of the argument and the type that it is written for") {
    const auto with{[](std::string_view call) {
        return fmt::format(R"(
            const Two = fn<'r>(comptime A: type, comptime B: type): type where A: 'r {{
                return struct {{ own: &'r i32, a: A, b: B }};
            }};
            const One = fn<'r>(comptime T: type): type where T: 'r {{
                return struct {{ own: &'r i32, item: T }};
            }};
            const own_of = fn<'r>(p: Two<'r>(&i32, &i32)): &'r i32 {{ return p.own; }};
            const second = fn<'a, 'b>(p: struct {{ One<'a>(&i32), One<'b>(&i32) }}): &'b i32 {{
                return p.1.own;
            }};
            const lasting = fn(x: &i32): &'static @TypeOf(*x) {{ _ = x; return &7; }};
            const named = fn<'a>(x: &i32, y: &'a i32): &'a @TypeOf(*x) {{ _ = x; return y; }};
            const alike = fn(x: &i32, y: &i32): @TypeOf(x) {{ _ = y; return x; }};
            pub const main = fn(): i32 {{
                let x: i32 = 1; let mut kept: builtin.Option(&i32) = .none;
                {{ let y: i32 = 2; kept = .some({}); }}
                return *kept!;
            }};
        )",
                           call);
    }};
    const auto [call, wanted]{GENERATE(table<std::string_view, u32>({
        {"own_of(.{ .own = &x, .a = &x, .b = &y })", 1},
        {"second(.{ .{ .own = &y, .item = &y }, .{ .own = &x, .item = &x } })", 1},
        {"lasting(&y)", 7},
        {"named(&y, &x)", 1},
    }))};
    CAPTURE(call);
    CHECK(helpers::compile_and_run(with(call)) == wanted);

    const std::string_view bad{
        GENERATE("own_of(.{ .own = &x, .a = &y, .b = &x })",
                 "second(.{ .{ .own = &x, .item = &x }, .{ .own = &x, .item = &y } })",
                 "alike(&y, &x)",
                 "named(&x, &y)")};
    CAPTURE(bad);
    CHECK(helpers::raised(with(bad), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A bound on one type of a pack is of that one alone") {
    const auto with{[](std::string_view items) {
        return fmt::format(R"(
            const Many = fn<'r>(comptime Ts: type...): type where Ts[0]: 'r {{
                return struct {{ own: &'r i32, a: Ts[0], b: Ts[1] }};
            }};
            const own_of = fn<'r>(m: Many<'r>(&i32, &u32)): &'r i32 {{ return m.own; }};
            pub const main = fn(): i32 {{
                let x: i32 = 1; let u: u32 = 1; let mut kept: builtin.Option(&i32) = .none;
                {{ let y: i32 = 2; let v: u32 = 2; _ = &y; _ = &v;
                   kept = .some(own_of(.{{ .own = &x, {} }})); }}
                return *kept!;
            }};
        )",
                           items);
    }};
    CHECK(helpers::compile_and_run(with(".a = &x, .b = &v")) == 1);
    CHECK(helpers::raised(with(".a = &y, .b = &u"), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("Two arguments of one type are told apart by what they were given for") {
    const auto                 with{[](std::string_view made, std::string_view kept) {
        return fmt::format(R"(
            const Get = interface {{ pub const get = fn(&self): &i32; }};
            const Two = fn(comptime A: type, comptime B: type): type {{
                return struct {{ a: A, b: B,
                    pub const first = fn(&self): A {{ return self.a; }};
                    pub const second = fn(&self): B {{ return self.b; }};
                    pub const down = fn(&self, n: i32): B {{
                        if (n == 0) {{ return self.b; }} return self.down(n - 1); }};
                    pub const cross = fn(&self, f: fn(p: A): B): B {{ return f(self.a); }};
                    pub const flip = fn(self): Two(B, A) {{ return .{{ .a = self.b, .b = self.a }}; }};
                    pub const Half = struct {{ x: B, pub const get = fn(&self): B {{ return self.x; }}; }};
                    pub const half = fn(&self): Half {{ return .{{ .x = self.b }}; }};
                }};
            }};
            const Deep = fn(comptime A: type, comptime B: type): type {{
                return struct {{ in: Two(B, A), pub const b = fn(&self): B {{ return self.in.a; }}; }};
            }};
            // What says less of a field than the others takes both together
            const Odd = fn(comptime A: type, comptime B: type): type {{
                const C = if (@sizeOf(A) > 0) B else A;
                return struct {{ a: A, c: C, pub const get = fn(&self): C {{ return self.c; }}; }};
            }};
            const pick = fn(comptime T: type, comptime U: type, x: T, y: U): U {{ _ = x; return y; }};
            const make = fn(comptime A: type, comptime B: type, a: A, b: B): Two(A, B) {{
                return .{{ .a = a, .b = b }};
            }};
            const same = fn(p: &i32): &i32 {{ return p; }};
            const one = fn(t: &Two(&i32, &i32)): &i32 {{ return t.a; }};
            pub const main = fn(): i32 {{
                let x: i32 = 1; let mut kept: builtin.Option(&i32) = .none;
                {{
                    let y: i32 = 2;
                    let t: {};
                    kept = .some({});
                }}
                return *kept!;
            }};
        )",
                           made,
                           kept);
    }};
    constexpr std::string_view TWO{"Two(&i32, &i32) = .{ .a = &y, .b = &x }"};
    constexpr std::string_view DEEP{"Deep(&i32, &i32) = .{ .in = .{ .a = &x, .b = &y } }"};
    const auto [made, good, bad]{
        GENERATE_COPY(table<std::string_view, std::string_view, std::string_view>({
            {TWO, "t.b", "t.a"},
            {TWO, "t.second()", "t.first()"},
            {TWO, "t.down(2)", "t.first()"},
            {TWO, "t.flip().a", "t.flip().b"},
            {TWO, "t.flip().first()", "t.flip().second()"},
            {TWO, "t.half().get()", "t.a"},
            {TWO, "pick(&i32, &i32, &y, &x)", "pick(&i32, &i32, &x, &y)"},
            {TWO, "make(&i32, &i32, &y, &x).b", "make(&i32, &i32, &x, &y).b"},
            {DEEP, "t.b()", "t.in.b"},
            // One known only by its type may be of either
            {TWO, "t.b", "one(&t)"},
        }))};
    CAPTURE(made, good, bad);
    CHECK(helpers::compile_and_run(with(made, good)) == 1);
    CHECK(helpers::raised(with(made, bad), sema::error::BORROW_OUTLIVED));

    // One given for the other by what the types happen to be is in both
    CHECK(helpers::compile_and_run(
              with("Two(&i32, &i32) = .{ .a = &x, .b = &x }", "t.cross(same)")) == 1);
    CHECK(helpers::raised(with(TWO, "t.cross(same)"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("Odd(&i32, &i32) = .{ .a = &x, .c = &y }", "t.get()"),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("What a pattern binds is what the variants and fields that it names hold") {
    const auto             with{[](std::string_view body) {
        return fmt::format(R"(
            const Pair = struct<'r> {{ a: []'r i32, b: []'r i32 }};
            const E = union<'r>(enum) {{ l: []'r i32, r: []'r i32, p: Pair<'r>, none: void }};
            const Two = fn(comptime A: type, comptime B: type): type {{
                return union(enum) {{ l: A, r: B, pub const right = fn(self, other: B): B {{
                    return match (self) {{ .r(|x|) => x, .l => other }}; }}; }}; }};
            pub const main = fn(): i32 {{
                let xs = [_]i32{{ 1, 7 }}; let x: []i32 = xs[..];
                let mut kept: []i32 = x; _ = &mut kept;
                {{ let ys = [_]i32{{ 2, 8 }}; let y: []i32 = ys[..]; {} }}
                return kept[0];
            }};
        )",
                           body);
    }};
    const std::string_view bad{
        GENERATE("let e: E = .{ .r = y }; kept = match (e) { .l(|v|) => v, .r(|v|) => v, _ => x };",
                 "let e: E = .{ .r = y }; kept = match (e) { .l(|v|), .r(|v|) => v, _ => x };",
                 "let e: E = .{ .r = y }; kept = match (e) { .r(|&v|) => *v, _ => x };",
                 "let e: E = .{ .p = .{ .a = x, .b = y } };"
                 "kept = match (e) { .p(.{ .b = |v| }) => v, _ => x };",
                 "let e: E = .{ .r = y }; let f: E = .{ .l = x };"
                 "kept = match (.{ f, e }) { .{ _, .r(|v|) } => v, _ => x };",
                 "let r: builtin.Result([]i32, []i32) = .err(y);"
                 "kept = match (r) { .ok(|v|) => v, .err(|v|) => v };",
                 "let r: builtin.Result([]i32, []i32) = .ok(y); if (r) |v| { kept = v; }",
                 "let r: builtin.Result([]i32, []i32) = .ok(y); kept = r!;",
                 "let t: Two([]i32, []i32) = .{ .r = y }; kept = t.right(x);",
                 "let t: Two([]i32, []i32) = .{ .l = x }; kept = t.right(y);")};
    CAPTURE(bad);
    CHECK(helpers::raised(with(bad), sema::error::BORROW_OUTLIVED));

    const std::string_view good{
        GENERATE("let e: E = .{ .p = .{ .a = x, .b = y } };"
                 "kept = match (e) { .p(.{ .a = |v| }) => v, _ => x };",
                 "let e: E = .{ .r = y }; let f: E = .{ .l = x };"
                 "kept = match (.{ f, e }) { .{ .l(|v|), _ } => v, _ => x };",
                 "let t: Two([]i32, []i32) = .{ .l = y }; kept = t.right(x);")};
    CAPTURE(good);
    CHECK(helpers::compile_and_run(with(good)) == 1);
}

TEST_CASE("A closure that moves a borrow within what it captures is followed") {
    const auto             with{[](std::string_view body) {
        return fmt::format(R"(
            const Pair = struct<'r> {{ a: []'r i32, b: []'r i32,
                pub const copy = fn(&mut self): void {{ self.b = self.a; }}; }};
            const Alike = fn(comptime A: type, comptime B: type): type {{ return struct {{ a: A, b: B,
                pub const copy = fn(&mut self): void {{ self.b = self.a; }}; }}; }};
            pub const main = fn(): i32 {{
                let xs = [_]i32{{ 1, 7 }}; let mut kept: []i32 = xs[..]; _ = &mut kept;
                {{
                    let ys = [_]i32{{ 2, 8 }}; let mut t: Pair = .{{ .a = ys[..], .b = xs[..] }};
                    let mut d: Alike([]i32, []i32) = .{{ .a = ys[..], .b = xs[..] }};
                    _ = &mut t; _ = &mut d; {}
                }}
                return kept[0];
            }};
        )",
                           body);
    }};
    const std::string_view bad{GENERATE(
        "let f = fn(): void |&mut t| { t.b = t.a; }; f(); kept = t.b;",
        "let f = fn(): void |&mut t| { t.copy(); }; f(); kept = t.b;",
        "let f = fn(): void |&mut t| { builtin.mem_swap(&mut t.a, &mut t.b); }; f(); kept = t.b;",
        // Where each field has a region of its own as well, in a copy that the closure keeps
        "let f = fn(): []i32 |mut d| { let was = d.b; d.copy(); return was; }; _ = f(); kept = "
        "f();",
        "let f = fn(): []i32 |mut d| { d.copy(); return d.b; }; kept = f();",
        "let f = fn(): void |&mut d| { d.copy(); }; f(); kept = d.b;",
        "let f = fn(): []i32 |mut t| { let was = t.b; t.b = t.a; return was; };"
        "_ = f(); kept = f();")};
    CAPTURE(bad);
    CHECK(helpers::raised(with(bad), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(
              with("let f = fn(): void |&mut t| { t.a = t.a[1..]; }; f(); kept = t.b;")) == 1);
}

} // namespace ghoti::tests
