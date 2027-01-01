#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("A type in a function names a runtime local's type through `@TypeOf`") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            let c = p;
            const S = struct { f: @TypeOf(c) };
            let s = S{ .f = c };
            return s.f;
        };
        pub const main = fn(): i32 { return f(3); };
    )") == 3);
}

TEST_CASE("A field typed by a runtime closure holds the closure") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: i32 };
        const mk = fn(p: P): i32 {
            let c = fn(x: i32): i32 { return x + p.a * p.b; };
            const S = struct { f: @TypeOf(c) };
            let s = S{ .f = c };
            return s.f(1);
        };
        const k = mk(.{ .a = 2, .b = 3 });
        pub const main = fn(): i32 { return k + mk(.{ .a = 1, .b = 1 }); };
    )") == 7 + 2);
}

TEST_CASE("A method's signature names a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            const S = struct {
                f: @TypeOf(p),
                const g = fn(x: @TypeOf(p)): @TypeOf(p) { return x + 1; };
            };
            let s = S{ .f = p };
            return S.g(s.f);
        };
        const k = f(1);
        pub const main = fn(): i32 { return f(3) + k; };
    )") == 4 + 2);
}

TEST_CASE("A member constant reads a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): usize {
            const S = struct { const n = @sizeOf(@TypeOf(p)); };
            return S.n;
        };
        pub const main = fn(): i32 { return @intCast(f(3)); };
    )") == 4);
}

TEST_CASE("A nested type names a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: u8): u8 {
            const Outer = struct {
                i: Inner,
                const Inner = struct { v: @TypeOf(p) };
            };
            const o = Outer{ .i = .{ .v = p } };
            return o.i.v;
        };
        pub const main = fn(): i32 { return f(7); };
    )") == 7);
}

TEST_CASE("Types sharing a runtime local's type are each their own") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: i32): i32 {
            let a = p;
            let b = p + 1;
            const S = struct { x: @TypeOf(a), y: @TypeOf(b) };
            const T = struct { x: @TypeOf(a), y: @TypeOf(b) };
            let s = S{ .x = a, .y = b };
            let t: T = .{ .x = s.x, .y = s.y };
            return t.x + t.y;
        };
        pub const main = fn(): i32 { return f(3); };
    )") == 7);
}

TEST_CASE("An enum's backing type and a union's tag name a runtime parameter's type") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(p: u8): u8 {
            const E = enum : @TypeOf(p) { a = 1, b = 2 };
            const U = union(E) { a: @TypeOf(p), b: bool };
            const u = U{ .a = p };
            return @backingInt(E.b) + u.a;
        };
        const k = f(1);
        pub const main = fn(): i32 { return f(7) + k; };
    )") == 9 + 3);
}

TEST_CASE("An enum's backing type isn't shadowed by its own variants") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = u8;
        const E = enum : Tag { Tag = 3, b = 4 };
        const U = union(E) { Tag: bool, b: i32, const E = bool; };
        pub const main = fn(): i32 {
            const u = U{ .b = 5 };
            return @backingInt(E.Tag) + u.b;
        };
    )") == 8);
}

TEST_CASE("A type that reads a runtime local's value is still rejected") {
    CHECK(helpers::raised(R"(
        const f = fn(p: i32): i32 {
            const S = struct {
                f: @TypeOf(p),
                const g = fn(): i32 { return p; };
            };
            return S.g();
        };
        pub const main = fn(): i32 { return f(3); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("A type in a function names itself in its fields and members") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Node = struct {
                value: i32,
                next: builtin.Option(^Node),
                pub const ZERO: Node = .{ .value = 5, .next = .none };
                pub const of = fn(value: i32): Node { return Node{ .value = value, .next = .none }; };
                pub const map = fn(&self, comptime U: type, f: auto): Node {
                    let u: U = f(self.value);
                    let made = fn(v: i32): Node { return Node.of(v); };
                    return made(@intCast(i32, u));
                };
            };
            let a = Node.of(1);
            let b: Node = .{ .value = 2, .next = .{ .some = ^a } };
            let twice = b.map(u8, fn(v: i32): u8 { return @intCast(u8, v * 2); });
            let next = if (b.next) |n| n.value else 0;
            return next * 100 + twice.value * 10 + Node.ZERO.value;
        };
    )") == 145);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Tree = union(enum) {
                leaf: i32,
                pair: [2]^Tree,
                pub const sum = fn(&self): i32 {
                    return match (self) { .leaf(|v|) => v, .pair(|p|) => p[0].sum() + p[1].sum(), };
                };
            };
            const Side = enum {
                left,
                right,
                pub const flip = fn(self): Side { return if (self == Side.left) .right else .left; };
            };
            let a: Tree = .{ .leaf = 4 };
            let b: Tree = .{ .leaf = 5 };
            let t: Tree = .{ .pair = .{ ^a, ^b } };
            return t.sum() * 10 + @intCast(i32, @backingInt(Side.left.flip()));
        };
    )") == 91);
}

TEST_CASE("A local type that names itself is one type per instance of its function") {
    CHECK(helpers::compile_and_run(R"(
        const List = fn(comptime T: type): type {
            const Link = struct {
                v: T,
                next: builtin.Option(^Link),
                pub const one = fn(v: T): Link { return Link{ .v = v, .next = .none }; };
            };
            return Link;
        };
        const f = fn(comptime T: type, v: T): i32 {
            const N: i32 = 3;
            const P = struct {
                x: T,
                pub const plus = fn(&self, o: &P): i32 { return @intCast(i32, self.x + o.x) + N; };
            };
            let p: P = .{ .x = v };
            return p.plus(&p);
        };
        pub const main = fn(): i32 {
            return List(i32).one(4).v * 10 + List(u8).one(3).v + f(i32, 1) * 10 + f(u8, 2);
        };
    )") == 43 + 57);
}

TEST_CASE("A type nested in a local type names both") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Outer = struct {
                v: i32,
                const Inner = struct {
                    up: ^Outer,
                    down: builtin.Option(^Inner),
                    pub const get = fn(&self): i32 { return self.up.v; };
                };
                pub const go = fn(&self): i32 {
                    const Deep = struct { o: ^Outer };
                    let d: Deep = .{ .o = ^*self };
                    return (Inner{ .up = d.o, .down = .none }).get();
                };
            };
            return (Outer{ .v = 6 }).go();
        };
    )") == 6);
}

TEST_CASE("An interface in a function names itself") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const N: i32 = 2;
            const I = interface {
                pub const v = fn(&self): i32 { return N; };
                pub const add = fn(&self, o: &dyn I): i32 { return self.v() * 10 + o.v(); };
            };
            @[derive(I)] const S = struct { pub const v = fn(&self): i32 { return 3; }; };
            @[derive(I)] const R = struct {};
            let s = S{};
            let r = R{};
            let d: &dyn I = &r;
            return s.add(&r) + d.add(&s);
        };
    )") == 32 + 23);
}

TEST_CASE("A local type's member may share the type's name, which it then hides") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const x = struct { x: i32, pub const get = fn(&self): i32 { return self.x; }; };
            const S = struct { pub const S = 5; pub const get = fn(): i32 { return S; }; };
            return (x{ .x = 4 }).get() * 10 + S.get();
        };
    )") == 45);
}

TEST_CASE("A local type that holds itself by value has no size") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            const P = struct { p: P };
            let p: P = undefined;
            _ = p;
            return 0;
        };
    )",
                          sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("A type uses the functions and type constructors declared around it") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Id = fn(comptime T: type): type { return T; };
            const add = fn(a: i32): i32 { return a + 1; };
            const twice = fn(a: auto): i32 { return a * 2; };
            const P = struct {
                x: Id(i32),
                pub const go = fn(&self): i32 { return twice(add(self.x)); };
            };
            return (P{ .x = 4 }).go();
        };
    )") == 10);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const twice = fn(a: auto): i32 { return a * 2; };
            const I = interface { pub const get = fn(&self): i32 { return twice(4); }; };
            @[derive(I)] const S = struct {};
            let s = S{};
            let d: &dyn I = &s;
            return d.get();
        };
    )") == 8);
    CHECK(helpers::raised(R"(
        const f = fn(n: i32): i32 {
            let add = fn(a: i32): i32 { return a + n; };
            const P = struct { pub const go = fn(): i32 { return add(1); }; };
            return P.go();
        };
        pub const main = fn(): i32 { return f(3); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("E2E: the methods of a type declared in a method read and change their own receiver") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            x: i32,
            pub const f = fn(&mut self): i32 {
                const In = struct {
                    y: i32,
                    pub const bump = fn(&mut self): void { self.y += 1; };
                    pub const nested = fn(self): i32 {
                        const Deep = struct {
                            z: i32,
                            pub const get = fn(&self): i32 { return self.z; };
                        };
                        let d: Deep = .{ .z = self.y * 2 };
                        return d.get() + self.y;
                    };
                };
                const Un = union(enum) {
                    n: i32,
                    pub const get = fn(&self): i32 { return match (*self) { .n(|v|) => v, }; };
                };
                let mut n: In = .{ .y = 3 };
                n.bump();
                self.x += n.nested();
                let u: Un = .{ .n = 5 };
                return self.x + u.get();
            };
        };
        pub const main = fn(): i32 { let mut s: S = .{ .x = 10 }; return s.f(); };
    )") == 27);
}

} // namespace ghoti::tests
