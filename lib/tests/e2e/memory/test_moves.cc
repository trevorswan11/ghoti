#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("`move x` gives the binding's value, for a local, a `let mut` and a parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Big = struct { a: [8]u64, b: u64 };
        const sum = fn(v: Big): u64 { return v.a[0] + v.a[7] + v.b; };
        const pass = fn(v: Big): Big { return v; };
        const twice = fn(n: i32): i32 { let m = move n; return m * 2; };
        pub const main = fn(): i32 {
            let mut big: Big = .{ .a = @splat(3), .b = 4 };
            let total = sum(move big);
            big = .{ .a = @splat(1), .b = 1 };
            let again = pass(move big);
            let kept = move again;
            let mut x: i32 = 5;
            let y = move x;
            x = 7;
            return @intCast(i32, total + kept.b) + y + x + twice(4);
        };
    )") == 10 + 1 + 5 + 7 + 8);
}

TEST_CASE("A move at compile time leaves the binding's memory undefined") {
    CHECK(helpers::compile_and_run(R"(
        const VALUE = blk: {
            let mut q: i32 = 20;
            let r = move q;
            q = 1;
            break :blk r + q;
        };
        pub const main = fn(): i32 { return VALUE; };
    )") == 21);

    helpers::expect_compile_error(R"(
        const VALUE = blk: {
            let mut q: i32 = 20;
            let at = ^q;
            let r = move q;
            break :blk r + at[0];
        };
        pub const main = fn(): i32 { return VALUE; };
    )");
}

TEST_CASE("A safe build fills a moved-from or undefined local with 0xaa") {
    CHECK(helpers::compile_and_run(R"(
        const take = fn(v: u32): void { _ = v; };
        pub const main = fn(): i32 {
            let mut x: u32 = 7;
            let at = ^x;
            take(move x);
            let mut fresh: u16 = undefined;
            let fresh_at = ^fresh;
            let moved: bool = at[0] == 0xaaaaaaaa;
            let unset: bool = fresh_at[0] == 0xaaaa;
            return @intFromBool(i32, moved) + @intFromBool(i32, unset) * 2;
        };
    )") == 3);
}

TEST_CASE("Move-only values are handed on by `move`, by a temporary and by `return`") {
    CHECK(helpers::compile_and_run(R"(
        @[move_only] const Conn = struct {
            fd: i32,

            pub const close = fn(&mut self): void { self.fd = -1; };
            pub const peek = fn(&self): i32 { return self.fd; };
        };
        const Pair = struct { a: Conn, n: i32 };
        @[move_only] const Box = fn(comptime T: type): type {
            return struct {
                v: T,

                pub const get = fn(&self): T { return self.v; };
            };
        };
        const open = fn(fd: i32): Conn { return .{ .fd = fd }; };
        const take = fn(c: Conn): i32 { return c.fd; };
        const pass = fn(c: Conn): Conn { return c; };
        const first = fn(c: bool, a: Conn, b: Conn): Conn {
            if (c) { return a; }
            let out = blk: { break :blk b; };
            return out;
        };
        pub const main = fn(): i32 {
            let a = open(1);
            let mut b = open(2);
            let total = take(move a) + take(open(3)) + b.peek();
            b.close();
            let c = pass(move b);
            let p: Pair = .{ .a = move c, .n = 4 };
            let boxed: Box(i32) = .{ .v = 5 };
            let d = first(true, open(6), open(7));
            return total + p.a.peek() + p.n + boxed.get() + take(move d);
        };
    )") == 6 - 1 + 4 + 5 + 6);
}

TEST_CASE("Two module-level types that use one blanket impl get methods of their own") {
    CHECK(helpers::compile_and_run(R"(
        const Twice = interface { pub const twice = fn(&self): i32; };
        const Value = interface { pub const value = fn(&self): i32; };
        impl(T: type) Twice for T where T: Value {
            pub const twice = fn(&self): i32 { return self.value() * 2; };
        }
        const A = struct { n: i32 };
        const B = struct { n: i32 };
        impl Value for A { pub const value = fn(&self): i32 { return self.n; }; }
        impl Value for B { pub const value = fn(&self): i32 { return self.n + 100; }; }
        pub const main = fn(): i32 {
            let a: A = .{ .n = 1 };
            let b: B = .{ .n = 2 };
            return a.twice() + b.twice();
        };
    )") == 2 + 204);
}

TEST_CASE("A move-only value isn't copied out of a reference given in its place (#1809)") {
    const std::string_view use{
        GENERATE("let x: Own = r; _ = x;",
                 "l = r;",
                 "let q = &mut l; q = r;",
                 "let q = &mut l; *q = r;",
                 "eat(r);",
                 "const give = fn(x: &mut Own): Own { return x; }; _ = give(r);",
                 "let h: Hold = .{ .own = r }; _ = h;",
                 "let mut h: Hold = .{ .own = .{ .n = 1 } }; h.own = r;",
                 "let xs = [_]Own{ r }; _ = xs;",
                 "let mut f: Far = .{ .own = &mut l }; f.set(r);")};
    CAPTURE(use);
    const auto program{[&](std::string_view mark) {
        return fmt::format(R"(
            {} const Own = struct {{ n: i32 }};
            const Hold = struct {{ own: Own }};
            const Far = struct<'r> {{ own: &'r mut Own,
                const set = fn(&mut self, to: &mut Own): void {{ self.own = to; }}; }};
            const eat = fn(x: Own): void {{ _ = x; }};
            pub const main = fn(): i32 {{
                let mut l: Own = .{{ .n = 1 }}; let mut m: Own = .{{ .n = 2 }}; let r = &mut m;
                _ = &mut l; {} return 7;
            }};
        )",
                           mark,
                           use);
    }};
    CHECK(helpers::raised(program("@[move_only]"), sema::error::MOVE_ONLY_COPY));
    // Nor in what is only asked about, though what never runs copies nothing
    const auto asked{[&](std::string_view what) {
        return helpers::compile_and_run(fmt::format(R"(
            @[move_only] const Own = struct {{ n: i32 }};
            const eat = fn(x: Own): i32 {{ return x.n; }};
            pub const main = fn(): i32 {{
                let mut m: Own = .{{ .n = 2 }}; let r = &mut m; _ = r.n;
                return if ({}) 1 else 0;
            }};
        )",
                                                    what));
    }};
    CHECK(asked("@compiles({ let x: Own = r; _ = x; })") == 0);
    CHECK(asked("@compiles({ let x = &r.n; _ = x; })") == 1);
    CHECK(asked("@TypeOf(eat(r)) == i32") == 1);
    // What is copied after one is asked about is still seen
    CHECK(helpers::raised(R"(
        @[move_only] const Own = struct { n: i32 };
        pub const main = fn(): i32 {
            let mut m: Own = .{ .n = 2 }; let r = &mut m;
            _ = @compiles({ let x: Own = r; _ = x; });
            let y: Own = r; return y.n;
        };
    )",
                          sema::error::MOVE_ONLY_COPY));
    // Any other is copied as ever
    CHECK(helpers::compile_and_run(program("")) == 7);
}

TEST_CASE("A copy out of a reference is found whatever another turn of an `unroll` copied") {
    const auto with{[](std::string_view given) {
        return fmt::format(R"(
            @[move_only] const Own = struct {{ n: i32 }};
            const each = fn(rest...): void {{
                unroll for (rest) |r| {{ let x: std_child(@TypeOf(r)) = r; _ = x; }}
            }};
            const std_child = fn(comptime T: type): type {{ return @typeInfo(T).reference.child; }};
            pub const main = fn(): i32 {{
                let mut n: i32 = 1; let mut o: Own = .{{ .n = 2 }}; _ = &mut n; _ = &mut o;
                each({}); return 7;
            }};
        )",
                           given);
    }};
    CHECK(helpers::raised(with("&mut n, &mut o"), sema::error::MOVE_ONLY_COPY));
    CHECK(helpers::raised(with("&mut o, &mut n"), sema::error::MOVE_ONLY_COPY));
    CHECK(helpers::compile_and_run(with("&mut n, &mut n")) == 7);
}

TEST_CASE("A match on several values leaves a move-only one where it is") {
    const auto program{[](std::string_view pattern, std::string_view value) {
        return fmt::format(R"(
            @[move_only] const Own = struct {{ n: i32 }};
            const pick = fn(items: []Own, k: i32): i32 {{
                return match (.{{ items[0], k }}) {{ .{{ {}, 0 }} => {}, .{{ _, _ }} => 3 }};
            }};
            pub const main = fn(): i32 {{
                let items = [_]Own{{ .{{ .n = 7 }} }};
                return pick(&items, 0) * 10 + pick(&items, 1);
            }};
        )",
                           pattern,
                           value);
    }};
    CHECK(helpers::compile_and_run(program("_", "4")) == 43);
    CHECK(helpers::raised(program("|own|", "own.n"), sema::error::MOVE_ONLY_COPY));
}

} // namespace ghoti::tests
