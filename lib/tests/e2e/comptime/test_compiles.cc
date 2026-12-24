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

} // namespace ghoti::tests
