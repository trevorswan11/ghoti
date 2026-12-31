#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

using helpers::mock_file;

TEST_CASE("a default method calls a method its interface requires") {
    CHECK(helpers::compile_and_run(R"(
        const Named = interface { pub const name = fn(&self): i32; };
        const Greeter = interface : Named {
            pub const greet = fn(&self): i32 { return self.name() + 1; };
        };
        const P = struct { id: i32 };
        impl Named for P { pub const name = fn(&self): i32 { return self.id; }; }
        impl Greeter for P {}

        // A bound on `Greeter` reaches `Named`'s methods too
        const twice = fn(x: impl Greeter): i32 { return x.name() + x.greet(); };

        pub const main = fn(): i32 {
            const p = P{ .id = 20 };
            return twice(p) + 1;
        };
    )") == 42);
}

TEST_CASE("an inherent impl method runs on an instance") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        impl Point {
            pub const sum = fn(&self): i32 { return self.x + self.y; };
        }
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 12, .y = 30 };
            return p.sum();
        };
    )") == 42);
}

TEST_CASE("an inherent impl static constructor runs via implicit access") {
    CHECK(helpers::compile_and_run(R"(
        const Box = struct { v: i32 };
        impl Box {
            pub const of = fn(v: i32): @This() { return .{ .v = v }; };
        }
        pub const main = fn(): i32 {
            let b = Box.of(7);
            return b.v;
        };
    )") == 7);
}

TEST_CASE("a trait impl method runs through static dispatch") {
    CHECK(helpers::compile_and_run(R"(
        const Doubler = interface {
            pub const apply = fn(&self, n: i32): i32;
        };
        const Twice = struct { factor: i32 };
        impl Doubler for Twice {
            pub const apply = fn(&self, n: i32): i32 { return n * self.factor; };
        }
        pub const main = fn(): i32 {
            let mut t = Twice{ .factor = 3 };
            return t.apply(14);
        };
    )") == 42);
}

TEST_CASE("a trait impl inherits and runs an interface default method") {
    CHECK(helpers::compile_and_run(R"(
        const Adder = interface {
            pub const step = fn(&self): i32;
            pub const stepThrice = fn(&self): i32 { return self.step() + self.step() + self.step(); };
        };
        const One = struct { by: i32 };
        impl Adder for One {
            pub const step = fn(&self): i32 { return self.by; };
        }
        pub const main = fn(): i32 {
            let mut o = One{ .by = 14 };
            return o.stepThrice();
        };
    )") == 42);
}

TEST_CASE("a type can implement two different interfaces") {
    CHECK(helpers::compile_and_run(R"(
        const Reader = interface { pub const rd = fn(&self): i32; };
        const Writer = interface { pub const wr = fn(&self): i32; };
        const Dev = struct { r: i32, w: i32 };
        impl Reader for Dev { pub const rd = fn(&self): i32 { return self.r; }; }
        impl Writer for Dev { pub const wr = fn(&self): i32 { return self.w; }; }
        pub const main = fn(): i32 {
            let mut d = Dev{ .r = 20, .w = 22 };
            return d.rd() + d.wr();
        };
    )") == 42);
}

TEST_CASE("an `impl I` bounded generic parameter dispatches to the argument's impl") {
    CHECK(helpers::compile_and_run(R"(
        const Doubler = interface { pub const apply = fn(&self, n: i32): i32; };
        const Twice = struct { k: i32 };
        impl Doubler for Twice { pub const apply = fn(&self, n: i32): i32 { return n * self.k; }; }
        const run = fn(d: &impl Doubler, n: i32): i32 { return d.apply(n); };
        pub const main = fn(): i32 {
            let mut t = Twice{ .k = 3 };
            return run(&t, 14);
        };
    )") == 42);
}

TEST_CASE("an `impl (A + B)` intersection parameter uses both interfaces") {
    CHECK(helpers::compile_and_run(R"(
        const R = interface { pub const rd = fn(&self): i32; };
        const W = interface { pub const wr = fn(&self): i32; };
        const Dev = struct { a: i32, b: i32 };
        impl R for Dev { pub const rd = fn(&self): i32 { return self.a; }; }
        impl W for Dev { pub const wr = fn(&self): i32 { return self.b; }; }
        const tee = fn(x: &impl (R + W)): i32 { return x.rd() + x.wr(); };
        pub const main = fn(): i32 {
            let mut d = Dev{ .a = 19, .b = 23 };
            return tee(&d);
        };
    )") == 42);
}

TEST_CASE("a parameterized inherent impl adds a method to every instantiation of its ctor") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        impl(T: type) Box(T) {
            pub const doubled = fn(&self): T { return self.val + self.val; };
        }
        pub const main = fn(): i32 {
            let mut b: Box(i32) = .{ .val = 21 };
            return b.doubled();
        };
    )") == 42);
}

TEST_CASE("one parameterized-impl method set serves repeated uses of the same instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        impl(T: type) Box(T) {
            pub const get = fn(&self): T { return self.val; };
        }
        pub const main = fn(): i32 {
            let mut a: Box(i32) = .{ .val = 20 };
            let mut b: Box(i32) = .{ .val = 22 };
            return a.get() + b.get();
        };
    )") == 42);
}

TEST_CASE("a function in the type's body meets an interface requirement (#882)") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface {
            pub const area = fn(&self): i32;
            pub const unit = fn(): i32;
            pub const doubled = fn(&self): i32 { return self.area() * 2; };
        };
        const Sq = struct {
            side: i32,
            pub const area = fn(&self): i32 { return self.side * self.side; };
            pub const unit = fn(): i32 { return 1; };
        };
        impl Shape for Sq {}

        const by_bound = fn(s: impl Shape): i32 { return s.area(); };
        const by_dyn = fn(s: &dyn Shape): i32 { return s.area(); };
        pub const main = fn(): i32 {
            const s = Sq{ .side = 3 };
            // 9 + 9 + 18 + 1 + 5
            return by_bound(s) + by_dyn(&s) + s.doubled() + Sq.unit() + 5;
        };
    )") == 42);
}

TEST_CASE("a function in the type's body takes the place of an interface default (#882)") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = interface {
            pub const count = fn(&self): i32;
            pub const bonus = fn(&self): i32 { return 0; };
        };
        const C = struct {
            n: i32,
            pub const count = fn(&self): i32 { return self.n; };
            pub const bonus = fn(&self): i32 { return 2; };
        };
        impl Counter for C {}

        // The bound reaches the body's `bonus`, as a direct call does
        const total = fn(c: impl Counter): i32 { return c.count() + c.bonus(); };
        pub const main = fn(): i32 {
            const c = C{ .n = 20 };
            return total(c) + c.bonus() + 18;
        };
    )") == 42);
}

TEST_CASE("a type constructor's body function meets a parameterized impl's requirement (#882)") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Box = fn(comptime T: type): type {
            return struct {
                val: T,
                pub const show = fn(&self): i32 { return @intCast(i32, self.val); };
            };
        };
        impl(T: type) Show for Box(T) {}

        const shown = fn(s: impl Show): i32 { return s.show(); };
        pub const main = fn(): i32 {
            const a: Box(i32) = .{ .val = 40 };
            const b: Box(u8) = .{ .val = 2 };
            return shown(a) + shown(b);
        };
    )") == 42);
}

TEST_CASE("an impl's methods read the target's own members by bare name") {
    CHECK(helpers::compile_and_run(R"(
        const I = interface { pub const f = fn(&self): i32; };
        const S = struct {
            x: i32,
            const Num = i32;
            const base: i32 = 2;
            const twice = fn(v: i32): i32 { return v * 2; };
            const get = fn(&self): i32 { return self.x; };
        };
        impl I for S { pub const f = fn(&self): i32 { return twice(self.get()) + base; }; }
        impl S {
            pub const conv = fn(&self, n: Num): Num { return n + self.x; };
            pub const later = fn(&self): i32 {
                const add = fn(v: i32): i32 { return twice(v); };
                return add(self.x);
            };
        }
        pub const main = fn(): i32 {
            const s = S{ .x = 5 };
            // 12 + 6 + 10
            return s.f() + s.conv(1) + s.later() + 14;
        };
    )") == 42);
}

TEST_CASE("a parameterized impl's methods read the ctor body's members by bare name") {
    CHECK(helpers::compile_and_run(R"(
        const I = interface { pub const f = fn(&self): i32; };
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                const twice = fn(n: T): T { return n * 2; };
            };
        };
        impl(T: type) I for Box(T) {
            pub const f = fn(&self): i32 { return @intCast(i32, twice(self.v)); };
        }
        impl(T: type) Box(T) { pub const g = fn(&self): T { return twice(self.v); }; }
        pub const main = fn(): i32 {
            const a: Box(i32) = .{ .v = 10 };
            const b: Box(u8) = .{ .v = 1 };
            return a.f() + @intCast(i32, b.g()) + 20;
        };
    )") == 42);
}

TEST_CASE("a parameterized trait impl over a local ctor dispatches statically") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        impl(T: type) Show for Box(T) {
            pub const show = fn(&self): i32 { return self.val; };
        }
        pub const main = fn(): i32 {
            let mut b: Box(i32) = .{ .val = 42 };
            return b.show();
        };
    )") == 42);
}

TEST_CASE("a parameterized impl with two type parameters remaps each independently") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        impl(A: type, B: type) Pair(A, B) {
            pub const first = fn(&self): A { return self.a; };
            pub const second = fn(&self): B { return self.b; };
        }
        pub const main = fn(): i32 {
            let mut p: Pair(i32, i64) = .{ .a = 30, .b = 12 };
            return p.first() + @intCast(i32, p.second());
        };
    )") == 42);
}

TEST_CASE("a parameterized impl folds a `comptime` parameter into its method bodies") {
    CHECK(helpers::compile_and_run(R"(
        const Ring = fn(comptime sz: usize): type { return struct { head: usize }; };
        impl(comptime n: usize) Ring(n) {
            pub const capacity = fn(&self): usize { return n; };
            pub const half = fn(&self): usize { return n / 2; };
        }
        pub const main = fn(): i32 {
            let mut r: Ring(28) = .{ .head = 0 };
            return @intCast(i32, r.capacity()) + @intCast(i32, r.half());
        };
    )") == 42);
}

TEST_CASE("a parameterized impl mixes a type and a `comptime` parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Slot = fn(comptime T: type, comptime tag: i32): type { return struct { val: T }; };
        impl(T: type, comptime tag: i32) Slot(T, tag) {
            pub const tagged = fn(&self): T { return self.val + tag; };
        }
        pub const main = fn(): i32 {
            let mut s: Slot(i32, 2) = .{ .val = 40 };
            return s.tagged();
        };
    )") == 42);
}

TEST_CASE("a `comptime` parameterized-impl param drives a runtime loop bound") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = fn(comptime limit: usize): type { return struct { base: i32 }; };
        impl(comptime n: usize) Counter(n) {
            pub const upto = fn(&self): i32 {
                let mut acc: i32 = self.base;
                let mut i: usize = 0;
                while (i < n) { acc = acc + 1; i = i + 1; }
                return acc;
            };
        }
        pub const main = fn(): i32 {
            let mut c: Counter(9) = .{ .base = 33 };
            return c.upto();
        };
    )") == 42);
}

TEST_CASE("a parameterized impl in a library module is used from the consumer") {
    CHECK(helpers::compile_and_run(
              R"(
        import "shapes.gh" as shapes;
        pub const main = fn(): i32 {
            let mut s: shapes.Scaled(i32) = .{ .base = 42 };
            return s.size();
        };
    )",
              helpers::make_vector<helpers::mock_file>(helpers::mock_file{
                  "shapes.gh",
                  R"(
            pub const Scaled = fn(comptime T: type): type { return struct { pub base: T }; };
            pub const Measure = interface { pub const size = fn(&self): i32; };
            impl(T: type) Measure for Scaled(T) {
                pub const size = fn(&self): i32 { return self.base; };
            }
        )",
                  "shapes",
              })) == 42);
}

TEST_CASE("`if comptime` on a parameterized-impl `comptime` param folds per instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const Buf = fn(comptime cap: usize): type { return struct { head: i32 }; };
        impl(comptime n: usize) Buf(n) {
            pub const kind = fn(&self): i32 {
                if comptime (n > 4) { return 100 + self.head; }
                return self.head;
            };
        }
        pub const main = fn(): i32 {
            let mut big: Buf(8) = .{ .head = 1 };
            let mut small: Buf(2) = .{ .head = 5 };
            return big.kind() + small.kind();
        };
    )") == 106);
}

TEST_CASE("`match comptime` on a parameterized-impl `comptime` param selects per instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const Buf = fn(comptime cap: usize): type { return struct { head: i32 }; };
        impl(comptime n: usize) Buf(n) {
            pub const bucket = fn(&self): i32 {
                return match comptime (n) { 0 => 0, 1 => 10, _ => 99 } + self.head;
            };
        }
        pub const main = fn(): i32 {
            let mut one: Buf(1) = .{ .head = 2 };
            let mut many: Buf(7) = .{ .head = 0 };
            return one.bucket() + many.bucket();
        };
    )") == 111);
}

TEST_CASE("a dead `if comptime` arm in a parameterized-impl body is never resolved") {
    // The `big` arm reads a field that does not exist; it must not be type-checked for
    // `Tag(false)`.
    CHECK(helpers::compile_and_run(R"(
        const Tag = fn(comptime big: bool): type { return struct { v: i32 }; };
        impl(comptime big: bool) Tag(big) {
            pub const describe = fn(&self): i32 {
                if comptime (big) { return self.v + self.missing_field; }
                return self.v;
            };
        }
        pub const main = fn(): i32 {
            let mut s: Tag(false) = .{ .v = 42 };
            return s.describe();
        };
    )") == 42);
}

TEST_CASE("a dead `match comptime` arm in a parameterized-impl body is never resolved") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = fn(comptime mode: i32): type { return struct { v: i32 }; };
        impl(comptime mode: i32) Tag(mode) {
            pub const run = fn(&self): i32 {
                return match comptime (mode) {
                    0 => self.v,
                    _ => self.v + self.only_when_nonzero,
                };
            };
        }
        pub const main = fn(): i32 {
            let mut s: Tag(0) = .{ .v = 42 };
            return s.run();
        };
    )") == 42);
}

TEST_CASE("an `impl (A + B + C)` intersection parameter accepts three interfaces") {
    CHECK(helpers::compile_and_run(R"(
        const A = interface { pub const a = fn(&self): i32; };
        const B = interface { pub const b = fn(&self): i32; };
        const C = interface { pub const c = fn(&self): i32; };
        const Dev = struct { n: i32 };
        impl A for Dev { pub const a = fn(&self): i32 { return self.n; }; }
        impl B for Dev { pub const b = fn(&self): i32 { return self.n * 2; }; }
        impl C for Dev { pub const c = fn(&self): i32 { return self.n * 3; }; }
        const sum = fn(x: &impl (A + B + C)): i32 { return x.a() + x.b() + x.c(); };
        pub const main = fn(): i32 {
            let mut d = Dev{ .n = 7 };
            return sum(&d);
        };
    )") == 42);
}

TEST_CASE("a method call through a `&dyn I` dispatches to the concrete impl") {
    CHECK(helpers::compile_and_run(R"(
        const W = interface { pub const val = fn(&self): i32; };
        const File = struct { fd: i32 };
        impl W for File { pub const val = fn(&self): i32 { return self.fd; }; }
        const use = fn(w: &dyn W): i32 { return w.val(); };
        pub const main = fn(): i32 {
            let mut f = File{ .fd = 42 };
            return use(&f);
        };
    )") == 42);
}

TEST_CASE("a `^dyn I` fat pointer carries a default method through its vtable") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface {
            pub const area = fn(&self): i32;
            pub const scaled = fn(&self, k: i32): i32 { return self.area() * k; };
        };
        const Box = struct { w: i32, h: i32 };
        impl Shape for Box { pub const area = fn(&self): i32 { return self.w * self.h; }; }
        const total = fn(s: ^dyn Shape): i32 { return s.area() + s.scaled(2); };
        pub const main = fn(): i32 {
            let mut b = Box{ .w = 3, .h = 4 };
            return total(^b);
        };
    )") == 36);
}

TEST_CASE("an impl method takes a `&dyn` of its own interface and calls through it") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface {
            pub const area = fn(&self): i32;
            pub const bigger = fn(&self, other: &dyn Shape): bool;
        };
        const Box = struct { w: i32, h: i32 };
        impl Shape for Box {
            pub const area = fn(&self): i32 { return self.w * self.h; };
            pub const bigger = fn(&self, other: &dyn Shape): bool {
                return self.area() > other.area();
            };
        }
        const Sq = struct { s: i32 };
        impl Shape for Sq {
            pub const area = fn(&self): i32 { return self.s * self.s; };
            pub const bigger = fn(&self, other: &dyn Shape): bool {
                return self.area() > other.area();
            };
        }
        const cmp = fn(a: &dyn Shape, b: &dyn Shape): bool { return a.bigger(b); };
        pub const main = fn(): i32 {
            let mut b = Box{ .w = 3, .h = 4 };
            let mut s = Sq{ .s = 5 };
            let mut r: i32 = 0;
            if (cmp(&s, &b)) { r = r + 10; }
            if (!cmp(&b, &s)) { r = r + 20; }
            if (!b.bigger(&s)) { r = r + 12; }
            return r;
        };
    )") == 42);
}

TEST_CASE("an interface method returns a `^dyn` of its own interface") {
    CHECK(helpers::compile_and_run(R"(
        const Link = interface {
            pub const val = fn(&self): i32;
            pub const next = fn(&self): ^dyn Link;
            pub const sum = fn(&self, n: i32): i32 {
                if (n == 0) { return self.val(); }
                return self.val() + self.next().sum(n - 1);
            };
        };
        const Node = struct { v: i32, nxt: ^dyn Link };
        impl Link for Node {
            pub const val = fn(&self): i32 { return self.v; };
            pub const next = fn(&self): ^dyn Link { return self.nxt; };
        }
        const Leaf = struct { v: i32 };
        impl Link for Leaf {
            pub const val = fn(&self): i32 { return self.v; };
            pub const next = fn(&self): ^dyn Link { return ^self; };
        }
        pub const main = fn(): i32 {
            let mut leaf = Leaf{ .v = 2 };
            let mut mid = Node{ .v = 10, .nxt = ^leaf };
            let mut head = Node{ .v = 30, .nxt = ^mid };
            return head.sum(2);
        };
    )") == 42);
}

TEST_CASE("two interfaces dispatch through `dyn` views of each other") {
    CHECK(helpers::compile_and_run(R"(
        const Node = interface { pub const accept = fn(&self, v: &mut dyn Visitor): void; };
        const Visitor = interface { pub const visit = fn(&mut self, n: &dyn Node, w: i32): void; };
        const Leaf = struct { w: i32 };
        impl Node for Leaf {
            pub const accept = fn(&self, v: &mut dyn Visitor): void { v.visit(self, self.w); };
        }
        const Summer = struct { total: i32 };
        impl Visitor for Summer {
            pub const visit = fn(&mut self, n: &dyn Node, w: i32): void {
                _ = n;
                self.total = self.total + w;
            };
        }
        pub const main = fn(): i32 {
            let a = Leaf{ .w = 40 };
            let b = Leaf{ .w = 2 };
            let mut s = Summer{ .total = 0 };
            a.accept(&mut s);
            b.accept(&mut s);
            return s.total;
        };
    )") == 42);
}

TEST_CASE("a `dyn` of its own interface substitutes a bound associated type") {
    CHECK(helpers::compile_and_run(R"(
        const Src = interface {
            Item: type;
            pub const get = fn(&self): Item;
            pub const add = fn(&self, other: &dyn Src(Item = Item)): Item;
        };
        const Num = struct { n: i32 };
        impl Src for Num {
            const Item = i32;
            pub const get = fn(&self): i32 { return self.n; };
            pub const add = fn(&self, other: &dyn Src(Item = i32)): i32 {
                return self.n + other.get();
            };
        }
        const total = fn(a: &dyn Src(Item = i32), b: &dyn Src(Item = i32)): i32 {
            return a.add(b);
        };
        pub const main = fn(): i32 {
            let x = Num{ .n = 40 };
            let y = Num{ .n = 2 };
            return total(&x, &y);
        };
    )") == 42);
}

TEST_CASE("`&dyn I` dispatches across a module boundary") {
    CHECK(
        helpers::compile_and_run(
            R"(
            import "sh.gh" as sh;
            const measure = fn(x: &dyn sh.Shape): i32 { return x.area(); };
            pub const main = fn(): i32 {
                let mut q: sh.Sq = .{ .s = 7 };
                return measure(&q) - 7;
            };
        )",
            {helpers::mock_file{"sh.gh",
                                R"(pub const Shape = interface { pub const area = fn(&self): i32; };
                     pub const Sq = struct { pub s: i32 };
                     impl Shape for Sq { pub const area = fn(&self): i32 { return self.s * self.s; }; })",
                                "sh"}}) == 42);
}

TEST_CASE("`&dyn I` fills a defaulted associated type declared in another module") {
    CHECK(helpers::compile_and_run(
              R"(
            import "sink.gh" as sk;
            const S = struct { total: i32 };
            impl sk.Outer.Sink for S {
                pub const put = fn(&mut self, v: i32): i32 {
                    self.total += v;
                    return self.total;
                };
            }
            const feed = fn(s: &mut dyn sk.Outer.Sink): i32 { return s.put(3); };
            pub const main = fn(): i32 {
                let mut s: S = .{ .total = 1 };
                return feed(&mut s);
            };
        )",
              {helpers::mock_file{"sink.gh",
                                  R"(pub const Outer = struct {
                         pub const Sink = interface {
                             Out: type = i32;
                             pub const put = fn(&mut self, v: i32): Out;
                         };
                     };)",
                                  "sink"}}) == 4);
}

TEST_CASE("an aliased bare `dyn I` dispatches through `&` and `^`, across modules") {
    CHECK(helpers::compile_and_run(
              R"(
            import "sink.gh" as sk;
            const S = struct { total: i32 };
            impl sk.Sink for S {
                const Out = i32;
                pub const put = fn(&mut self, v: i32): i32 {
                    self.total += v;
                    return self.total;
                };
            }
            const by_ref = fn(s: &mut sk.Bound): i32 { return s.put(3); };
            const by_ptr = fn(s: ^mut sk.Bound): i32 { return s.put(3); };
            pub const main = fn(): i32 {
                let mut s: S = .{ .total = 1 };
                let a = by_ref(&mut s);
                return a + by_ptr(^mut s);
            };
        )",
              {helpers::mock_file{"sink.gh",
                                  R"(pub const Sink = interface {
                         Out: type;
                         pub const put = fn(&mut self, v: i32): Out;
                     };
                     pub const Bound = dyn Sink(Out = i32);)",
                                  "sink"}}) == 11);
}

TEST_CASE("`[]^dyn I` iterates a heterogeneous collection through the vtable") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const v = fn(&self): i32; };
        const A = struct { a: i32 };
        impl N for A { pub const v = fn(&self): i32 { return self.a; }; }
        const sumAll = fn(xs: []^dyn N): i32 {
            let mut total: i32 = 0;
            for (xs) |x| { total = total + x.v(); }
            return total;
        };
        pub const main = fn(): i32 {
            let mut p = A{ .a = 10 };
            let mut q = A{ .a = 32 };
            let mut arr: [2]^dyn N = .{ ^p, ^q };
            return sumAll(arr[..]);
        };
    )") == 42);
}

TEST_CASE("`&dyn I(Assoc = T)` substitutes the associated type in method signatures") {
    CHECK(helpers::compile_and_run(R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Box = struct { v: i32 };
        impl Src for Box {
            const Item = i32;
            pub const first = fn(&self): Item { return self.v; };
        }
        const takeFirst = fn(s: &dyn Src(Item = i32)): i32 { return s.first(); };
        pub const main = fn(): i32 {
            let mut b = Box{ .v = 42 };
            return takeFirst(&b);
        };
    )") == 42);
}

TEST_CASE("`impl I(Assoc = T)` and `where T: I(Assoc = T)` bounds dispatch statically") {
    CHECK(helpers::compile_and_run(R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Box = struct { v: i32 };
        impl Src for Box {
            const Item = i32;
            pub const first = fn(&self): Item { return self.v; };
        }
        const by_impl = fn(s: &impl Src(Item = i32)): i32 { return s.first(); };
        const by_where = fn(comptime T: type, s: &T): i32 where T: Src(Item = i32) {
            return s.first();
        };
        const make = fn(v: i32): impl Src(Item = i32) { return Box{ .v = v }; };
        pub const main = fn(): i32 {
            let b = make(40);
            return by_impl(&b) + by_where(Box, &b) - 38;
        };
    )") == 42);
}

TEST_CASE("two impls of the same interface keep distinct methods under static and dyn dispatch") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const A = struct { x: i32 };
        const B = struct { y: i32 };
        impl N for A { pub const get = fn(&self): i32 { return self.x; }; }
        impl N for B { pub const get = fn(&self): i32 { return self.y * 10; }; }
        const dyn_get = fn(n: &dyn N): i32 { return n.get(); };
        pub const main = fn(): i32 {
            let mut a = A{ .x = 1 };
            let mut b = B{ .y = 2 };
            return a.get() + b.get() + dyn_get(&a) + dyn_get(&b);
        };
    )") == 42);
}

TEST_CASE("a `&dyn I` argument coerces from a plain `&mut T`") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const bump = fn(&mut self): i32; };
        const Ctr = struct { n: i32 };
        impl N for Ctr { pub const bump = fn(&mut self): i32 { self.n = self.n + 1; return self.n; }; }
        const run = fn(x: &mut dyn N): i32 { return x.bump() + x.bump(); };
        pub const main = fn(): i32 {
            let mut c = Ctr{ .n = 19 };
            return run(&mut c);
        };
    )") == 41);
}

TEST_CASE("a `^dyn I` stored in a struct field dispatches when used later") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Src = struct { v: i32 };
        impl N for Src { pub const get = fn(&self): i32 { return self.v; }; }
        const Holder = struct { inner: ^dyn N };
        const readHeld = fn(h: &Holder): i32 { return h.inner.get(); };
        pub const main = fn(): i32 {
            let mut s = Src{ .v = 42 };
            let mut h = Holder{ .inner = ^s };
            return readHeld(&h);
        };
    )") == 42);
}

TEST_CASE("several methods dispatch through one `&dyn I`") {
    CHECK(helpers::compile_and_run(R"(
        const Vec = interface {
            pub const x = fn(&self): i32;
            pub const y = fn(&self): i32;
            pub const z = fn(&self): i32;
        };
        const P = struct { a: i32, b: i32, c: i32 };
        impl Vec for P {
            pub const x = fn(&self): i32 { return self.a; };
            pub const y = fn(&self): i32 { return self.b; };
            pub const z = fn(&self): i32 { return self.c; };
        }
        const norm = fn(v: &dyn Vec): i32 { return v.x() + v.y() + v.z(); };
        pub const main = fn(): i32 {
            let mut p = P{ .a = 12, .b = 14, .c = 16 };
            return norm(&p);
        };
    )") == 42);
}

TEST_CASE("a `&dyn I` passes through two call layers") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const T = struct { v: i32 };
        impl N for T { pub const get = fn(&self): i32 { return self.v; }; }
        const inner = fn(n: &dyn N): i32 { return n.get(); };
        const outer = fn(n: &dyn N): i32 { return inner(n) + 1; };
        pub const main = fn(): i32 {
            let mut t = T{ .v = 41 };
            return outer(&t);
        };
    )") == 42);
}

TEST_CASE("a `&mut dyn I` method mutates state observed by a later `&dyn I` call") {
    CHECK(helpers::compile_and_run(R"(
        const Acc = interface {
            pub const add = fn(&mut self, n: i32): void;
            pub const total = fn(&self): i32;
        };
        const Sum = struct { s: i32 };
        impl Acc for Sum {
            pub const add = fn(&mut self, n: i32): void { self.s = self.s + n; };
            pub const total = fn(&self): i32 { return self.s; };
        }
        const fill = fn(a: &mut dyn Acc): void { a.add(20); a.add(22); };
        pub const main = fn(): i32 {
            let mut sum = Sum{ .s = 0 };
            fill(&mut sum);
            let mut view: &dyn Acc = &sum;
            return view.total();
        };
    )") == 42);
}

TEST_CASE("a `&dyn I` default method calls a required method through the same vtable") {
    CHECK(helpers::compile_and_run(R"(
        const Countable = interface {
            pub const count = fn(&self): i32;
            pub const isEmpty = fn(&self): i32 { if (self.count() == 0) { return 1; } return 0; };
        };
        const Bag = struct { n: i32 };
        impl Countable for Bag { pub const count = fn(&self): i32 { return self.n; }; }
        const check = fn(c: &dyn Countable): i32 { return c.count() * 10 + c.isEmpty(); };
        pub const main = fn(): i32 {
            let mut b = Bag{ .n = 4 };
            return check(&b) + 2;
        };
    )") == 42);
}

TEST_CASE("`impl` works on every aggregate kind (enum, union, extern, packed)") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface {
            pub const v = fn(&self): i32;
            pub const twice = fn(&self): i32 { return self.v() * 2; };
        };
        const Dir = enum : i32 { A = 3, B = 7 };
        impl N for Dir { pub const v = fn(&self): i32 { return 1; }; }
        const Tag = union(enum) { i: i32, f: f32 };
        impl N for Tag { pub const v = fn(&self): i32 { return self.i; }; }
        const Ext = extern struct { a: i32, b: i32 };
        impl N for Ext { pub const v = fn(&self): i32 { return self.a; }; }
        const Pk = packed struct { a: i32, b: i32 };
        impl Pk { pub const sum = fn(&self): i32 { return self.a + self.b; }; }
        const EU = extern union { a: i32, b: f32 };
        impl EU { pub const geti = fn(&self): i32 { return self.a; }; }
        const EPk = extern packed struct { a: i32, b: u8 };
        impl EPk { pub const geta = fn(&self): i32 { return self.a; }; }
        pub const main = fn(): i32 {
            let mut d = Dir.A;
            let mut t: Tag = .{ .i = 5 };
            let mut e: Ext = .{ .a = 6, .b = 0 };
            let mut p: Pk = .{ .a = 4, .b = 3 };
            let mut u: EU = .{ .a = 8 };
            let mut q: EPk = .{ .a = 3, .b = 0 };
            let mut view: &dyn N = &t;
            return d.twice() + view.v() + e.v() + p.sum() + u.geti() + q.geta();
        };
    )") == 2 + 5 + 6 + 7 + 8 + 3);
}

TEST_CASE("`@dynCast` gives the object behind a `&dyn I` when it is the type asked for") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const v = fn(&self): i32; };
        const T = struct { a: i32, b: i32 };
        const U = struct { a: i32, b: i32 };
        impl N for T { pub const v = fn(&self): i32 { return self.a; }; }
        impl N for U { pub const v = fn(&self): i32 { return self.a; }; }
        const back = fn(w: &dyn N): i32 {
            return match (@dynCast(T, w)) {
                .some(|t|) => t.a + t.b,
                .none => -1,
            };
        };
        pub const main = fn(): i32 {
            let x = T{ .a = 20, .b = 22 };
            let y = U{ .a = 20, .b = 22 };
            if (back(&y) != -1) return 1;
            return back(&x);
        };
    )") == 42);
}

TEST_CASE("`@dynCast` from a `&mut dyn I` gives a `&mut T`") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        const Other = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        impl N for Other { pub const get = fn(&self): i32 { return self.n; }; }
        const bump = fn(w: &mut dyn N): void {
            let .some(|c|) = @dynCast(Cell, w) else return;
            c.n = c.n + 1;
        };
        pub const main = fn(): i32 {
            let mut cell = Cell{ .n = 41 };
            let mut other = Other{ .n = 7 };
            bump(&mut cell);
            bump(&mut other);
            return if (other.n == 7) cell.n else 0;
        };
    )") == 42);
}

TEST_CASE("`@dynCast` tells apart impls with identical bodies and empty interfaces") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const v = fn(&self): i32; };
        const E = interface {};
        const A = struct { x: i32 };
        const B = struct { x: i32 };
        impl N for A { pub const v = fn(&self): i32 { return self.x; }; }
        impl N for B { pub const v = fn(&self): i32 { return self.x; }; }
        impl E for A {}
        impl E for B {}
        const is_a = fn(w: &dyn N): bool { return @dynCast(A, w).is_some(); };
        const empty_a = fn(w: &dyn E): bool { return @dynCast(A, w).is_some(); };
        pub const main = fn(): i32 {
            let a = A{ .x = 1 };
            let b = B{ .x = 1 };
            if (!is_a(&a) or is_a(&b)) return 1;
            if (!empty_a(&a) or empty_a(&b)) return 2;
            return 0;
        };
    )") == 0);
}

TEST_CASE("`@dynCast` after an upcast, to a generic type, and through `mut?` and `^dyn`") {
    CHECK(helpers::compile_and_run(R"(
        const B = interface { pub const b = fn(&self): i32; };
        const A = interface : B { pub const a = fn(&self): i32; };
        const T = struct { x: i32 };
        const U = struct { x: i32 };
        impl B for T { pub const b = fn(&self): i32 { return self.x; }; }
        impl A for T { pub const a = fn(&self): i32 { return self.x; }; }
        impl B for U { pub const b = fn(&self): i32 { return self.x; }; }
        impl A for U { pub const a = fn(&self): i32 { return self.x; }; }
        const Box = fn(comptime X: type): type { return struct { v: X }; };
        impl(X: type) B for Box(X) { pub const b = fn(&self): i32 { return 7; }; }

        const is = fn(comptime X: type, w: &dyn B): bool { return @dynCast(X, w).is_some(); };
        const via = fn(w: &dyn A): i32 {
            let up: &dyn B = w;
            return @dynCast(T, up).unwrap().x;
        };
        const poly = fn(w: &mut? dyn B): &mut? T { return @dynCast(T, w).unwrap(); };

        pub const main = fn(): i32 {
            let mut t = T{ .x = 5 };
            let u = U{ .x = 6 };
            let bi = Box(i32){ .v = 1 };
            let bu = Box(u8){ .v = 1 };
            if (via(&t) != 5) return 1;
            if (!is(T, &t) or is(T, &u) or !is(U, &u)) return 2;
            if (!is(Box(i32), &bi) or is(Box(i32), &bu) or !is(Box(u8), &bu)) return 3;
            poly(&mut t).x = 9;
            if (t.x != 9 or poly(&t).x != 9) return 4;
            let p: ^dyn B = ^t;
            if (@dynCast(T, p).is_none() or @dynCast(U, p).is_some()) return 5;
            return 0;
        };
    )") == 0);
}

TEST_CASE("`@dynCast` knows a type from another module") {
    constexpr std::string_view SHAPES{R"(
        pub const Shape = interface { pub const area = fn(&self): i32; };
        pub const Square = struct { pub side: i32 };
        impl Shape for Square { pub const area = fn(&self): i32 { return self.side * self.side; }; }
        pub const square = fn(side: i32): Square { return .{ .side = side }; };
    )"};
    CHECK(helpers::compile_and_run(
              R"(
            import "shapes.gh" as s;
            const Circle = struct { r: i32 };
            impl s.Shape for Circle { pub const area = fn(&self): i32 { return 3 * self.r * self.r; }; }
            const side = fn(w: &dyn s.Shape): i32 {
                let .some(|sq|) = @dynCast(s.Square, w) else return -1;
                return sq.side;
            };
            pub const main = fn(): i32 {
                let sq = s.square(6);
                let c = Circle{ .r = 1 };
                return if (side(&c) == -1) side(&sq) else 0;
            };
        )",
              {mock_file{"shapes.gh", SHAPES, "shapes"}}) == 6);
}

TEST_CASE("`@dynCast` is answered at compile time for a `dyn` known there") {
    CHECK(helpers::compile_and_run(R"(
        const N = interface { pub const v = fn(&self): i32; };
        const T = struct { a: i32 };
        const U = struct { a: i32 };
        impl N for T { pub const v = fn(&self): i32 { return self.a; }; }
        impl N for U { pub const v = fn(&self): i32 { return self.a; }; }

        let gt: T = .{ .a = 5 };
        const dg: &dyn N = &gt;

        const probe = fn(w: &dyn N): i32 {
            return match (@dynCast(T, w)) { .some(|t|) => t.a, .none => -1 };
        };
        const local = fn(): i32 {
            let t = T{ .a = 7 };
            let u = U{ .a = 8 };
            return probe(&t) * 10 + (if (probe(&u) == -1) 1 else 0);
        };

        const folded = local();
        const from_global = @dynCast(T, dg).is_some();
        const not_u = @dynCast(U, dg).is_none();

        pub const main = fn(): i32 {
            if (folded != 71) return 1;
            if (!from_global or !not_u) return 2;
            if (@dynCast(T, dg).unwrap().a != 5 or @dynCast(U, dg).is_some()) return 3;
            return 0;
        };
    )") == 0);
}

TEST_CASE("A `dyn` over a global becomes one of a required interface at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const B = interface { pub const b = fn(&self): i32; };
        const A = interface : B { pub const a = fn(&self): i32; };
        const T = struct { x: i32 };
        const U = struct { x: i32 };
        impl B for T { pub const b = fn(&self): i32 { return self.x; }; }
        impl A for T { pub const a = fn(&self): i32 { return self.x * 2; }; }
        impl B for U { pub const b = fn(&self): i32 { return self.x; }; }
        let gt: T = .{ .x = 5 };
        const da: &dyn A = &gt;
        const db: &dyn B = da;
        const is_t = @dynCast(T, db).is_some();
        const is_u = @dynCast(U, db).is_some();
        pub const main = fn(): i32 {
            if (!is_t or is_u) return 1;
            return db.b() + da.a();
        };
    )") == 15);
}

TEST_CASE("Two impls in separate modules sharing an interface") {
    constexpr std::string_view IFACE_MOD{R"(
        pub const Adder = interface {
            pub const base = fn(&self): i32;
            pub const add_three = fn(&self): i32 {
                return self.base() + 3;
            };
        };
    )"};
    constexpr std::string_view MOD_A{R"(
        import "iface.gh" as i;
        pub const AType = struct { v: i32 };
        impl i.Adder for AType {
            pub const base = fn(&self): i32 { return self.v; };
        }
        pub const make_a = fn(): i32 {
            let mut a = AType{ .v = 4 };
            return a.add_three();
        };
    )"};
    const auto                 exit_code{helpers::compile_and_run(
        R"(
            import "iface.gh" as i;
            import "mod_a.gh" as ma;
            const BType = struct { v: i32 };
            impl i.Adder for BType {
                pub const base = fn(&self): i32 { return self.v; };
            }
            pub const main = fn(): i32 {
                let mut b = BType{ .v = 0 };
                return ma.make_a();
            };
        )",
        {
            mock_file{"iface.gh", IFACE_MOD, "iface"},
            mock_file{"mod_a.gh", MOD_A, "mod_a"},
        })};
    CHECK(exit_code == 7);
}

TEST_CASE("Multiple impls of shared interface retain inherited defaults") {
    constexpr std::string_view IFACE_MOD{R"(
        pub const Greeter = interface {
            pub const code = fn(&self): i32;
            pub const score = fn(&self): i32 {
                return self.code() * 2;
            };
        };
    )"};
    const auto                 exit_code{helpers::compile_and_run(
        R"(
            import "greeter.gh" as g;
            const Alpha = struct { c: i32 };
            impl g.Greeter for Alpha {
                pub const code = fn(&self): i32 { return self.c; };
            }
            const Beta = struct { c: i32 };
            impl g.Greeter for Beta {
                pub const code = fn(&self): i32 { return self.c; };
            }
            pub const main = fn(): i32 {
                let mut a = Alpha{ .c = 2 };
                let mut b = Beta{ .c = 3 };
                return (a.score() - 4) + (b.score() + 1);
            };
        )",
        {mock_file{"greeter.gh", IFACE_MOD, "greeter"}})};
    CHECK(exit_code == 7);
}

TEST_CASE("Cross-module inherited default method compiles and runs") {
    constexpr std::string_view IFACE_MOD{R"(
        pub const Describable = interface {
            pub const id = fn(&self): i32;
            pub const boosted_id = fn(&self): i32 {
                return self.id() + 5;
            };
        };
    )"};
    const auto                 exit_code{helpers::compile_and_run(
        R"(
            import "iface.gh" as iface;
            const Item = struct { val: i32 };
            impl iface.Describable for Item {
                pub const id = fn(&self): i32 { return self.val; };
            }
            pub const main = fn(): i32 {
                let mut it = Item{ .val = 2 };
                return it.boosted_id();
            };
        )",
        {mock_file{"iface.gh", IFACE_MOD, "iface"}})};
    CHECK(exit_code == 7);
}

TEST_CASE("a global variable initialized with a `^dyn I` fat pointer dispatches methods") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = interface {
            pub const get = fn(&self): i32;
        };
        const MyCounter = struct { val: i32 };
        impl Counter for MyCounter {
            pub const get = fn(&self): i32 { return self.val; };
        }
        const Holder = struct {
            vtable: ^dyn Counter,
        };
        let mut counter_impl: MyCounter = .{ .val = 42 };
        pub let mut global_holder: Holder = .{
            .vtable = ^counter_impl,
        };
        pub const main = fn(): i32 {
            return global_holder.vtable.get();
        };
    )") == 42);
}

TEST_CASE(
    "a global variable initialized with a mutable `^mut dyn I` fat pointer dispatches methods") {
    CHECK(helpers::compile_and_run(R"(
        const Resetter = interface {
            pub const reset = fn(&mut self, v: i32): void;
            pub const get = fn(&self): i32;
        };
        const State = struct { val: i32 };
        impl Resetter for State {
            pub const reset = fn(&mut self, v: i32): void { self.val = v; };
            pub const get = fn(&self): i32 { return self.val; };
        }
        const Wrapper = struct {
            ptr: ^mut dyn Resetter,
        };
        let mut state_impl: State = .{ .val = 10 };
        pub let mut wrapper: Wrapper = .{
            .ptr = ^mut state_impl,
        };
        pub const main = fn(): i32 {
            wrapper.ptr.reset(42);
            return wrapper.ptr.get();
        };
    )") == 42);
}

TEST_CASE("an impl method may share a name with a module-level declaration") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface {
            const format = fn(&self): i32;
        };
        const format = fn(v: auto): i32 { return v.format() + 1; };
        const Point = struct { x: i32 };
        impl Show for Point {
            const format = fn(&self): i32 { return self.x; };
        }
        pub const main = fn(): i32 {
            let p = Point{ .x = 20 };
            return format(p) + p.format() + 1;
        };
    )") == 42);
}

TEST_CASE("a parameterized impl fills each expansion's own vtable, defaults included") {
    CHECK(helpers::compile_and_run(R"(
        const Sink = interface {
            pub const put = fn(&mut self, x: i32): i32;
            pub const put_twice = fn(&mut self, x: i32): i32 {
                return self.put(x) + self.put(x);
            };
        };
        const Box = fn(comptime T: type): type {
            return struct { pub total: T = 0 };
        };
        impl(T: type) Sink for Box(T) {
            pub const put = fn(&mut self, x: i32): i32 {
                self.total += @intCast(T, x);
                return x;
            };
        }
        pub const main = fn(): i32 {
            let mut wide: Box(i64) = .{};
            let mut narrow: Box(i8) = .{};
            let a: &mut dyn Sink = &mut wide;
            let b: &mut dyn Sink = &mut narrow;
            if (a.put(3) != 3 or a.put_twice(4) != 8) { return 1; }
            if (b.put_twice(5) != 10) { return 2; }
            return @intCast(i32, wide.total) + @intCast(i32, narrow.total);
        };
    )") == 21);
}

TEST_CASE("an impl written for one instance of a type constructor is called by its own name") {
    CHECK(helpers::compile_and_run(R"(
        const Sink = interface {
            pub const put = fn(&mut self, x: i64): i64;
        };
        const Box = fn(comptime T: type): type {
            return struct { pub total: T = 0 };
        };
        impl Box(i64) {
            pub const add = fn(&mut self, x: i64): i64 {
                self.total += x;
                return self.total;
            };
        }
        impl Sink for Box(i64) {
            pub const put = fn(&mut self, x: i64): i64 { return self.add(x * 10); };
        }
        pub const main = fn(): i32 {
            let mut b: Box(i64) = .{};
            _ = b.add(3);
            let s: &mut dyn Sink = &mut b;
            return @intCast(i32, s.put(4));
        };
    )") == 43);
}

TEST_CASE("A `dyn` built at compile time dispatches to its impl, and runtime code reads it") {
    constexpr std::string_view SHOW{R"(
        const I = interface { const f = fn(&self): i32; };
        const S = struct { x: i32 };
        impl I for S { pub const f = fn(&self): i32 { return self.x; }; }
    )"};
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const id = fn(o: &dyn I): &dyn I {{ return o; }};
        const t = fn(): i32 {{
            const s: S = .{{ .x = 2 }};
            const d: &dyn I = &s;
            return d.f() + id(d).f();
        }};
        const v = t();
        pub const main = fn(): i32 {{ return v; }};
    )",
                                               SHOW)) == 4);
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const call = fn(o: &dyn I): i32 {{ return o.f(); }};
        const s: S = .{{ .x = 4 }};
        const d: &dyn I = &s;
        pub const main = fn(): i32 {{ return call(d) + d.f(); }};
    )",
                                               SHOW)) == 8);
}

TEST_CASE("An impl target's fixed arguments pick the instances it covers") {
    constexpr std::string_view PAIR{R"(
        const I = interface { const f = fn(&self): i32; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
    )"};
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        impl(T: type) I for Pair(T, i32) {{ pub const f = fn(&self): i32 {{ return 1; }}; }}
        impl I for Pair(u8, i64) {{ pub const f = fn(&self): i32 {{ return 2; }}; }}
        impl(T: type) I for Pair(T, []u8) {{ pub const f = fn(&self): i32 {{ return 3; }}; }}
        pub const main = fn(): i32 {{
            const p: Pair(u16, i32) = .{{ .a = 1, .b = 2 }};
            const q: Pair(u8, i64) = .{{ .a = 1, .b = 2 }};
            const r: Pair(u16, []u8) = .{{ .a = 1, .b = "x" }};
            return p.f() + q.f() * 10 + r.f() * 40;
        }};
    )",
                                               PAIR)) == 141);

    // Two that meet at `Pair(u8, i32)` with neither inside the other are reported where written
    CHECK(helpers::raised(fmt::format(R"({}
        impl(T: type) I for Pair(T, i32) {{ pub const f = fn(&self): i32 {{ return 1; }}; }}
        impl(U: type) I for Pair(u8, U) {{ pub const f = fn(&self): i32 {{ return 2; }}; }}
    )",
                                      PAIR),
                          sema::error::DUPLICATE_IMPL));

    CHECK(helpers::raised(fmt::format(R"({}
        impl(T: type) I for Pair(T, i32) {{ pub const f = fn(&self): i32 {{ return self.b; }}; }}
        const g = fn(): i32 {{ const p: Pair(u8, i64) = .{{ .a = 1, .b = 2 }}; return p.f(); }};
    )",
                                      PAIR),
                          sema::error::UNDECLARED_IDENTIFIER));
    CHECK(helpers::raised(fmt::format(R"({}
        impl(T: type) I for Pair(T, i32) {{ pub const f = fn(&self): i32 {{ return 1; }}; }}
        impl(U: type) I for Pair(u8, U) {{ pub const f = fn(&self): i32 {{ return 2; }}; }}
        const g = fn(): i32 {{ const p: Pair(u8, i32) = .{{ .a = 1, .b = 2 }}; return p.f(); }};
    )",
                                      PAIR),
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE(
    "A parameterized impl's target calls a constructor with its parameters, or shapes of them") {
    constexpr std::string_view DEFS{R"(
        const I = interface { const f = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        const B8 = Box(u8);
    )"};
    CHECK(helpers::raised(fmt::format(R"({}
        impl(T: type) I for B8 {{ pub const f = fn(&self): i32 {{ return 1; }}; }}
        const g = fn(): i32 {{ const b: B8 = .{{ .v = 1 }}; return b.f(); }};
    )",
                                      DEFS),
                          sema::error::TYPE_MISMATCH));
    // A shape in a constructor's argument is matched as one written alone is
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        impl(T: type) I for Pair([]T, i32) {{
            pub const f = fn(&self): i32 {{ let first: T = self.a[0]; return self.b + first; }};
        }}
        const g = fn(s: []u8): i32 {{
            const p: Pair([]u8, i32) = .{{ .a = s, .b = 2 }};
            return p.f();
        }};
        pub const main = fn(): i32 {{ return g("\x07i"); }};
    )",
                                               DEFS)) == 9);
}

TEST_CASE("An impl target binds a parameter nested in a constructor argument at any depth") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        impl(T: type) Show for Pair(Box(T), i32) {
            pub const show = fn(&self): i32 { return @intCast(i32, @sizeOf(T)) * 100 + self.b; };
        }
        impl(T: type) Show for Pair(T, T) {
            pub const show = fn(&self): i32 { return 7; };
        }
        impl(T: type) Show for Box(Box(Box(T))) {
            pub const show = fn(&self): i32 { return @intCast(i32, @sizeOf(T)); };
        }
        pub const main = fn(): i32 {
            const p = Pair(Box(u16), i32){ .a = .{ .v = 1 }, .b = 3 };
            const q = Pair(u8, u8){ .a = 1, .b = 2 };
            const r = Box(Box(Box(u32))){ .v = .{ .v = .{ .v = 1 } } };
            return p.show() + q.show() + r.show();
        };
    )") == 203 + 7 + 4);
}

TEST_CASE("A parameter named twice in an impl target takes one value") {
    const auto result{helpers::type_check_diags(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        impl(T: type) Show for Pair(T, T) { pub const show = fn(&self): i32 { return 7; }; }
        const f = fn(): i32 { const q = Pair(u8, u16){ .a = 1, .b = 2 }; return q.show(); };
    )")};
    CHECK(result.has_code(sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("A nested impl target wins over one covering it") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        impl(T: type) Show for Pair(Box(T), i32) { pub const show = fn(&self): i32 { return 1; }; }
        impl(T: type) Show for Pair(T, i32) { pub const show = fn(&self): i32 { return 2; }; }
        pub const main = fn(): i32 {
            const p = Pair(Box(u8), i32){ .a = .{ .v = 1 }, .b = 3 };
            const q = Pair(u8, i32){ .a = 1, .b = 3 };
            return p.show() * 10 + q.show();
        };
    )") == 12);
}

TEST_CASE("A parameterized impl's method is analyzed only for a target that uses it") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { const show = fn(&self): i32; };
        const Get = interface { const get = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T, n: i32 }; };
        const show_value = fn(value: auto): i32 {
            if comptime (@TypeOf(value) == i32) return value;
            @compileError("no show for " ++ @typeName(@TypeOf(value)));
        };
        impl(T: type) Show for Box(T) {
            const show = fn(&self): i32 { return show_value(self.v) + 1; };
        }
        impl(T: type) Get for Box(T) {
            const get = fn(&self): i32 { return self.n; };
        }
        const S = struct { x: u8 };
        pub const main = fn(): i32 {
            const b: Box(S) = .{ .v = .{ .x = 1 }, .n = 3 };
            const c: Box(i32) = .{ .v = 4, .n = 0 };
            return b.get() + c.show();
        };
    )") == 8);
}

TEST_CASE("a `dyn` of an interface reaches the methods of the interfaces it requires") {
    CHECK(helpers::compile_and_run(R"(
        const Base = interface { pub const base = fn(&self): i32; };
        const Mid = interface : Base { pub const mid = fn(&self): i32; };
        const Top = interface : Mid { pub const top = fn(&self): i32; };
        const A = struct { a: i32 };
        impl Base for A { pub const base = fn(&self): i32 { return self.a; }; }
        impl Mid for A { pub const mid = fn(&self): i32 { return 3 * self.a; }; }
        impl Top for A { pub const top = fn(&self): i32 { return 5 * self.a; }; }
        const B = struct { b: i32 };
        impl Base for B { pub const base = fn(&self): i32 { return 2; }; }
        impl Mid for B { pub const mid = fn(&self): i32 { return 4; }; }
        impl Top for B { pub const top = fn(&self): i32 { return 8; }; }

        const sum = fn(t: &dyn Top): i32 { return t.base() + t.mid() + t.top(); };
        const just_base = fn(b: &dyn Base): i32 { return b.base(); };
        pub const main = fn(): i32 {
            let a = A{ .a = 1 };
            let b = B{ .b = 0 };
            let t: &dyn Top = &b;
            let up: &dyn Base = t;
            return sum(&a) + sum(&b) + just_base(t) + up.base() + Base.base(t);
        };
    )") == 9 + 14 + 2 + 2 + 2);
    // A by-value `self` in a required interface makes the `dyn` unsafe as well
    CHECK(helpers::raised(R"(
        const Base = interface { pub const take = fn(self): i32; };
        const Top = interface : Base { pub const top = fn(&self): i32; };
        const f = fn(t: &dyn Top): i32 { return t.top(); };
    )",
                          sema::error::DYN_BY_VALUE_SELF));
}

TEST_CASE("an interface in a function reads the function's constants and types") {
    const auto body{GENERATE(
        as<std::string_view>{},
        "const N: i32 = 7; const I = interface { pub const get = fn(&self): i32 { return N; }; };",
        "let n: i32 = 7; const I = interface { pub const get = fn(&self): i32 { return n; }; };",
        "const T = i32; const I = interface { pub const get = fn(&self): T { return 7; }; };",
        "const N: i32 = 7; const I = interface { const V: i32 = N; pub const get = fn(&self): i32 "
        "{ "
        "return V; }; };",
        "const N: i32 = 3; const J = interface { pub const j = fn(&self): i32 { return N; }; }; "
        "const I = interface : J { pub const get = fn(&self): i32 { return self.j() + N + 1; }; "
        "};")};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        pub const main = fn(): i32 {{
            {}
            @[derive(I)] const S = struct {{}};
            const bounded = fn(v: impl I): i32 {{ return v.get(); }};
            let s = S{{}};
            let d: &dyn I = &s;
            return s.get() + bounded(s) * 2 + d.get() * 3;
        }};
    )",
                                               body)) == 42);
}

TEST_CASE("an interface in a generic is one interface per instance") {
    CHECK(helpers::compile_and_run(R"(
        const size = fn(comptime T: type): i32 {
            const I = interface {
                pub const get = fn(&self): i32 { return @intCast(i32, @sizeOf(T)); };
            };
            @[derive(I)] const S = struct {};
            return (S{}).get();
        };
        pub const main = fn(): i32 { return size(u16) * 10 + size(i32); };
    )") == 24);
}

TEST_CASE("an interface constructor's default methods read its parameters") {
    CHECK(helpers::compile_and_run(R"(
        const Size = fn(comptime n: i32): type {
            return interface { pub const size = fn(&self): i32 { return n; }; };
        };
        const Of = fn(comptime T: type, comptime n: T): type {
            return interface {
                const Out: type = T;
                pub const of = fn(&self): Out { return n; };
            };
        };
        const Second = fn(comptime xs...): type {
            return interface { pub const second = fn(&self): i32 { return xs[1]; }; };
        };
        @[derive(Size(1), Size(2), Second(1, 5, 3))] const A = struct {};
        const Of9 = Of(i32, 9);
        impl Of9 for A {}
        pub const main = fn(): i32 {
            let a = A{};
            let d: &dyn Of9 = &a;
            return Size(1).size(&a) * 100 + Size(2).size(&a) * 10 + a.second() + a.of() + d.of();
        };
    )") == 143);
}

TEST_CASE("an interface in a type constructor reads that instance's members") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime n: i32): type {
            return struct {
                pub const K: i32 = n + 1;
                pub const I = interface {
                    const V: i32 = K;
                    pub const get = fn(&self): i32 { return K + V; };
                };
            };
        };
        @[derive(Box(2).I)] const A = struct {};
        @[derive(Box(4).I)] const B = struct {};
        pub const main = fn(): i32 { return (A{}).get() * 10 + (B{}).get(); };
    )") == 70);
}

TEST_CASE("an interface can't read a value known only at runtime") {
    CHECK(helpers::raised(R"(
        const f = fn(n: i32): i32 {
            const I = interface { pub const get = fn(&self): i32 { return n; }; };
            @[derive(I)] const S = struct {};
            return (S{}).get();
        };
        pub const main = fn(): i32 { return f(3); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("an impl's method matches a signature that names an associated type or a parameter") {
    const auto [iface, name]{GENERATE(table<std::string_view, std::string_view>({
        {"const I = interface { const Out: type; pub const to = fn(&self): Out; };", "I"},
        {"const C = fn(comptime T: type): type { return interface { const Out: type; pub const to "
         "= fn(&self): T; }; };",
         "C(i32)"},
    }))};
    const auto program{[&](std::string_view returned) {
        return fmt::format(R"(
            {}
            const S = struct {{}};
            impl {} for S {{
                const Out: type = i32;
                pub const to = fn(&self): {} {{ return 5; }};
            }}
            pub const main = fn(): i32 {{ _ = (S{{}}).to(); return 0; }};
        )",
                           iface,
                           name,
                           returned);
    }};
    helpers::expect_accepted(program("i32"));
    CHECK(helpers::raised(program("i64"), sema::error::IMPL_SIGNATURE_MISMATCH));
}

TEST_CASE("a `dyn` or a bound names an interface a constructor makes") {
    const auto [taken, passed]{GENERATE(table<std::string_view, std::string_view>({
        {"&dyn Conv(i32)", "&S{}"},
        {"&dyn Conv(i32)(Out = u8)", "&S{}"},
        {"&dyn ns.Conv(i32)(Out = u8)", "&S{}"},
        {"&dyn ns.Conv(ns.id(i32))(Out = u8)", "&S{}"},
        {"impl Conv(i32)", "S{}"},
        {"impl Conv(i32)(Out = u8)", "S{}"},
        {"impl (Conv(i32)(Out = u8) + Other)", "S{}"},
    }))};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Conv = fn(comptime T: type): type {{
            return interface {{ Out: type = u8; pub const to = fn(&self): T; }};
        }};
        const ns = struct {{
            pub const Conv = Conv_;
            pub const id = fn(comptime T: type): type {{ return T; }};
        }};
        const Conv_ = Conv;
        const Other = interface {{}};
        const S = struct {{}};
        impl Conv(i32) for S {{ const Out: type = u8; pub const to = fn(&self): i32 {{ return 5; }}; }}
        impl Other for S {{}}
        const go = fn(v: {}): i32 {{ return v.to(); }};
        const Alias = &dyn Conv(i32);
        pub const main = fn(): i32 {{ let a: Alias = &S{{}}; return go({}) * 10 + a.to(); }};
    )",
                                               taken,
                                               passed)) == 55);
}

TEST_CASE("a binding on a constructed interface is checked like any other") {
    const auto [taken, passed, code]{
        GENERATE(table<std::string_view, std::string_view, sema::error>({
            {"&dyn Conv(i32)(Out = u16)", "&S{}", sema::error::TYPE_MISMATCH},
            {"&dyn Conv(i32)(None = u8)", "&S{}", sema::error::DYN_UNBOUND_ASSOC},
            {"&dyn Conv(i32)", "&S{}", sema::error::DYN_UNBOUND_ASSOC},
            {"&dyn Conv(i64)(Out = u8)", "&S{}", sema::error::TYPE_MISMATCH},
            {"impl Conv(i32)(Out = u16)", "S{}", sema::error::UNSATISFIED_BOUND},
        }))};
    CHECK(helpers::raised(fmt::format(R"(
        const Conv = fn(comptime T: type): type {{
            return interface {{ Out: type; pub const to = fn(&self): T; }};
        }};
        const S = struct {{}};
        impl Conv(i32) for S {{ const Out: type = u8; pub const to = fn(&self): i32 {{ return 5; }}; }}
        const go = fn(v: {}): void {{ _ = v; }};
        pub const main = fn(): i32 {{ go({}); return 0; }};
    )",
                                      taken,
                                      passed),
                          code));
}

} // namespace ghoti::tests
