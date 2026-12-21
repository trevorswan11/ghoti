#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("A union keeps its tag in the spare values of a bool, an enum, a tag or another union") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const E = enum : u8 { a, b, c };
        const D = enum { a, b, c };
        const Sparse = enum : u8 { lo = 250, hi = 3 };
        const Open = enum : u8 { a, b, _ };
        const Flags = struct { n: u32, on: bool };
        const Tri = union(enum) { yes: bool, no: void, maybe: void };
        const NONE_B: Option(bool) = .none;
        const SOME_T: Option(bool) = .some(true);
        const NEST: [4]Option(Option(bool)) = .{ .none, .some(.none), .some(.some(false)), .some(.some(true)) };
        const F_NONE: Option(Flags) = .none;
        const F_SOME: Option(Flags) = .some(.{ .n = 7, .on = true });
        const ARR: Option([2]bool) = .some(.{ true, false });

        test "sizes" {
            @expect(@sizeOf(Option(bool)) == 1);
            @expect(@sizeOf(Option(E)) == 1);
            @expect(@sizeOf(Option(D)) == 1);
            @expect(@sizeOf(Option(Sparse)) == 1);
            @expect(@sizeOf(Option(Open)) == 2);
            @expect(@sizeOf(Option(u8)) == 2);
            @expect(@sizeOf(Option(Option(u8))) == 2);
            @expect(@sizeOf(Option(Option(bool))) == 1);
            @expect(@sizeOf(Option(Option(Option(bool)))) == 1);
            @expect(@sizeOf(Option(Flags)) == @sizeOf(Flags));
            @expect(@sizeOf(Tri) == 1);
            @expect(@sizeOf(Option([2]bool)) == 2);
        }

        test "bool" {
            let mut o: Option(bool) = .none;
            @expect(o.is_none());
            o = .some(false);
            @expect(o.is_some() and !o.unwrap());
            o = .some(true);
            @expect(o.unwrap());
            if (o) |&mut b| { *b = false; }
            @expect(o == .some(false));
            @expect(NONE_B.is_none() and SOME_T.unwrap());
        }

        test "nested" {
            @expect(NEST[0].is_none());
            @expect(NEST[1].unwrap().is_none());
            @expect(!NEST[2].unwrap().unwrap());
            @expect(NEST[3].unwrap().unwrap());
            let mut i: usize = 0;
            i += 2;
            @expect(NEST[i].is_some() and NEST[i].unwrap().is_some() and !NEST[i].unwrap().unwrap());
            let mut n: Option(Option(Option(bool))) = .some(.some(.none));
            @expect(n.unwrap().unwrap().is_none());
            n = .some(.none);
            @expect(n.unwrap().is_none());
            n = .none;
            @expect(n.is_none());
            n = .some(.some(.some(true)));
            @expect(n.unwrap().unwrap().unwrap());
        }

        test "enums" {
            let mut e: Option(E) = .none;
            @expect(e.is_none());
            e = .some(.c);
            @expect(e.unwrap() == .c);
            let mut s: Option(Sparse) = .some(.lo);
            @expect(s.unwrap() == .lo);
            s = .some(.hi);
            @expect(s.unwrap() == .hi);
            s = .none;
            @expect(s.is_none());
        }

        test "tri and tag niches" {
            let mut t: Tri = .maybe;
            @expect(t == .maybe);
            t = .no;
            @expect(t == .no and t != .maybe and t != .yes);
            t = .{ .yes = true };
            @expect(match (t) { .yes(|b|) => b, .no => false, .maybe => false });
            let mut b: Option(Option(u8)) = .some(.none);
            @expect(b.is_some() and b.unwrap().is_none());
            b = .none;
            @expect(b.is_none());
            b = .some(.some(200));
            @expect(b.unwrap().unwrap() == 200);
        }

        test "struct and array payloads" {
            @expect(F_NONE.is_none());
            @expect(F_SOME.unwrap().n == 7 and F_SOME.unwrap().on);
            let mut f: Option(Flags) = .some(.{ .n = 1, .on = false });
            @expect(f.unwrap().n == 1 and !f.unwrap().on);
            f = .none;
            @expect(f.is_none());
            @expect(ARR.unwrap()[0] and !ARR.unwrap()[1]);
        }
    )") == 0);
}

TEST_CASE("A `union(E)` whose tag is in a niche still tells its variants apart by name") {
    CHECK(helpers::compile_and_run_tests(R"(
        const E = enum : u8 { a = 5, b = 9, c = 1 };
        const U = union(E) { c: void, a: bool, b: void };

        test "explicit enum values and fields out of order" {
            @expect(@sizeOf(U) == 1);
            let mut u: U = .b;
            @expect(u == .b and u != .c);
            let e: E = u;
            @expect(e == .b and @backingInt(e) == 9);
            u = .c;
            @expect(@as(E, u) == .c);
            u = .{ .a = true };
            @expect(@as(E, u) == .a and u.a);
            @expect(match (u) { .a(|v|) => v, .b => false, .c => false });
        }
    )") == 0);
}

TEST_CASE("A union with more empty variants than its payload has spare values keeps a tag") {
    // A `bool` spares 254 values
    const auto program{[](usize empties) {
        std::string source{"const U = union(enum) { flag: bool,"};
        for (usize i{0}; i < empties; ++i) { source += fmt::format(" v{}: void,", i); }
        source += fmt::format(R"( }};
            test "size and last variant" {{
                let mut u: U = .v{0};
                @expect(u == .v{0} and u != .v0 and u != .flag);
                u = .{{ .flag = true }};
                @expect(u == .flag and u.flag);
                u = .v0;
                @expect(u == .v0);
                @expect(@sizeOf(U) == {1});
            }}
        )",
                              empties - 1,
                              empties <= 254 ? 1 : 2);
        return source;
    }};
    CHECK(helpers::compile_and_run_tests(program(254)) == 0);
    CHECK(helpers::compile_and_run_tests(program(255)) == 0);
}

} // namespace ghoti::tests
