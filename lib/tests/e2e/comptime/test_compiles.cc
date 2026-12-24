#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a program branches on whether a block compiles, per instance of a generic") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const Show = interface { pub const show = fn(&self): i32; };
        impl Show for Point { pub const show = fn(&self): i32 { return self.x * 10; }; }
        const describe = fn(v: &auto): i32 {
            if comptime (@compiles({ _ = v.show(); })) {
                return v.show();
            } else if comptime (@compiles({ _ = *v + 1; })) {
                return *v + 1;
            }
            return -1;
        };
        pub const main = fn(): i32 {
            let p: Point = .{ .x = 4, .y = 0 };
            let n: i32 = 6;
            let on: bool = true;
            return describe(&p) + describe(&n) + describe(&on);
        };
    )") == 40 + 7 - 1);
}

TEST_CASE("a probe's block never runs, and leaves a runtime value it names untouched") {
    CHECK(helpers::compile_and_run(R"(
        const bump = fn(n: &mut i32): i32 {
            n += 100;
            return n;
        };
        pub const main = fn(): i32 {
            let mut total: i32 = 5;
            const fine = @compiles({
                total = bump(&mut total);
                return total;
            });
            const broken = @compiles({ total = "text"; });
            const codes = @compileErrors({ total = bump(&total); });
            return total + (if (fine) 10 else 0) + (if (broken) 20 else 0) +
                @intCast(i32, codes.len);
        };
    )") == 5 + 10 + 1);
}

TEST_CASE("the codes a probe gives are compared and counted at runtime") {
    CHECK(helpers::compile_and_run(R"(
        @[move_only] const Conn = struct { fd: i32 };
        const take = fn(c: Conn): i32 { return c.fd; };
        const FOUND = @compileErrors({
            let c: Conn = .{ .fd = 1 };
            let d = c;
            _ = take(move d) + take(move c);
        });
        pub const main = fn(): i32 {
            let mut copies: i32 = 0;
            for (FOUND) |code| {
                if (code == .move_only_copy) copies += 1;
            }
            return copies * 10 + @intCast(i32, FOUND.len);
        };
    )") == 11);
}

TEST_CASE("a vtable a probe built first has its methods when the program uses it") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Sized = interface : Shape { pub const sides = fn(&self): i32; };
        const Square = struct { side: i32 };
        impl Shape for Square { pub const area = fn(&self): i32 { return self.side * self.side; }; }
        impl Sized for Square { pub const sides = fn(&self): i32 { return 4; }; }
        const measure = fn(s: &dyn Shape): i32 { return s.area(); };
        const count = fn(s: &dyn Sized): i32 { return s.sides() + s.area(); };
        pub const main = fn(): i32 {
            let sq: Square = .{ .side = 3 };
            const ok = @compiles({ _ = measure(&sq) + count(&sq); });
            return if (ok) measure(&sq) + count(&sq) else 1;
        };
    )") == 9 + 4 + 9);
}

TEST_CASE("a constant a probe read first has the functions it holds when the program calls them") {
    CHECK(helpers::compile_and_run(R"(
        const one = fn(): i32 { return 1; };
        const two = fn(): i32 { return 2; };
        const Ops = struct { first: fn(): i32, second: fn(): i32 };
        const TABLE = [_]fn(): i32{ one, two };
        const OPS: Ops = .{ .first = two, .second = one };
        pub const main = fn(): i32 {
            let mut i: usize = 1;
            _ = &i;
            const ok = @compiles({ _ = TABLE[i]() + OPS.first(); });
            return if (ok) TABLE[i]() * 10 + OPS.second() else 1;
        };
    )") == 21);
}

TEST_CASE("what only a probe uses stays out of the program, broken bodies included") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Odd = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Shape for Odd(T) {
            pub const area = fn(&self): i32 { return self.v.missing(); };
        }
        const measure = fn(s: &dyn Shape): i32 { return s.area(); };
        const broken = fn(comptime T: type): fn(): i32 {
            return fn(): i32 { return T.missing(); };
        };
        pub const main = fn(): i32 {
            let odd: Odd(i32) = .{ .v = 1 };
            const through_vtable = @compileErrors({ _ = measure(&odd); });
            const through_table = @compiles({
                const table = [_]fn(): i32{ broken(i32) };
                _ = table[0]();
            });
            return @intCast(i32, through_vtable.len) * 10 + @intFromBool(i32, through_table);
        };
    )") == 10);
}

} // namespace ghoti::tests
