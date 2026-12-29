#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("A union with one payload keeps its tag in a pointer that is never null") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const Pair = struct<'r> { n: u32, r: &'r u8 };
        const Slot = union<'r>(enum) { empty: void, full: []'r u8 };
        const Lone = union<'r>(enum) { only: &'r u8 };
        const PTR = @sizeOf(usize);

        test "references, slices and functions" {
            @expect(@sizeOf(Option(&u8)) == PTR and @alignOf(Option(&u8)) == PTR);
            @expect(@sizeOf(Option(&mut u8)) == PTR);
            @expect(@sizeOf(Option([]u8)) == 2 * PTR);
            @expect(@sizeOf(Option([:0]u8)) == 2 * PTR);
            @expect(@sizeOf(Option(fn(): void)) == PTR);
            @expect(@sizeOf(Option(dyn Fn(): void)) == 2 * PTR);
            @expect(@sizeOf(Option(extern fn(): void)) == PTR);
            @expect(@sizeOf(Slot) == 2 * PTR);
            @expect(@sizeOf(Lone) == PTR);
        }

        test "a pointer inside a struct, a tuple or an array" {
            @expect(@sizeOf(Option(Pair)) == @sizeOf(Pair));
            @expect(@sizeOf(Option(struct { u8, &u8 })) == 2 * PTR);
            @expect(@sizeOf(Option([2][]u8)) == 4 * PTR);
        }
    )") == 0);
}

TEST_CASE("A union falls back to a separate tag when its payload has too few spare values") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const Three = union<'r>(enum) { a: &'r u8, b: void, c: void };
        const Two = union<'r>(enum) { a: &'r u8, b: &'r u8 };
        const Raw = extern struct { r: ^u8 };
        const PTR = @sizeOf(usize);

        test "sizes" {
            @expect(@sizeOf(Three) == 2 * PTR);
            @expect(@sizeOf(Two) == 2 * PTR);
            @expect(@sizeOf(Option(^u8)) == 2 * PTR);
            @expect(@sizeOf(Option(usize)) == 2 * PTR);
            @expect(@sizeOf(Option(Raw)) == 2 * PTR);
            @expect(@sizeOf(Option(Option(&u8))) == 2 * PTR);
        }

        test "each variant is told apart" {
            let x: u8 = 3;
            let mut t: Three = .c;
            @expect(t == .c and t != .b);
            t = .{ .a = &x };
            @expect(match (t) { .a(|r|) => *r == 3, .b => false, .c => false });
            let nested: Option(Option(&u8)) = .some(.none);
            @expect(nested.is_some() and nested.unwrap().is_none());
        }
    )") == 0);
}

TEST_CASE("A union whose tag is a null pointer matches, unwraps and compares as before") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const first = fn(xs: []u8): Option(&u8) {
            if (xs.len == 0) return .none;
            return .some(&xs[0]);
        };
        const doubled = fn(xs: []u8): Option(u32) {
            let v = first(xs)?;
            return .some(@as(u32, *v) * 2);
        };

        test "match, captures and unwraps" {
            @expect(first("").is_none());
            @expect(*first("xy").unwrap() == 'x');
            @expect(doubled("").is_none());
            @expect(doubled("\x04").unwrap() == 8);
            @expect(first("a") != .none and first("") == .none);
            @expect(*first("q")! == 'q');
            let n = if (first("z")) |r| @as(u32, *r) else 0;
            @expect(n == 'z');
        }

        test "a function that may be missing" {
            const add_one = fn(x: u8): u8 { return x + 1; };
            let mut f: Option(fn(x: u8): u8) = .none;
            @expect(f.is_none());
            f = .some(add_one);
            @expect(f.unwrap()(4) == 5);
            let thin: Option(extern fn(x: u8): u8) = .none;
            @expect(thin.is_none());
        }
    )") == 0);
}

TEST_CASE("A write through a payload reference keeps the variant active") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const Pair = struct<'r> { n: u32, r: &'r mut u8 };

        test "captures by reference, take and get_or_insert" {
            let mut x: u8 = 1;
            let mut o: Option(Pair) = .some(.{ .n = 1, .r = &mut x });
            if (o) |&mut p| {
                p.n = 5;
                *p.r = 2;
            }
            let got = o.unwrap();
            @expect(got.n == 5 and x == 2);
            let taken = o.take();
            @expect(o.is_none() and taken.unwrap().n == 5);
            let slot = o.get_or_insert(.{ .n = 9, .r = &mut x });
            slot.n += 1;
            @expect(o.unwrap().n == 10);
            o = .none;
            @expect(o.is_none());
        }

        test "a field assignment makes its variant the active one" {
            const Slot = union<'r>(enum) { empty: void, full: []'r u8 };
            let mut s: Slot = .empty;
            @expect(s == .empty);
            s.full = "abc";
            @expect(s == .full and s.full.len == 3);
            s.full = "";
            @expect(s == .full);
            s = .empty;
            @expect(s == .empty);
        }
    )") == 0);
}

TEST_CASE("Constants and globals of a union whose tag is a null pointer hold each variant") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const Pair = struct<'r> { n: u32, r: &'r u8 };
        const K: u8 = 7;
        let mut g_none: Option(&u8) = .none;
        let mut g_some: Option(&u8) = .some(&K);
        const TABLE: [3]Option([]u8) = .{ .some("ab"), .none, .some("") };
        const PAIRS: [2]Option(Pair) = .{ .none, .some(.{ .n = 4, .r = &K }) };
        const AT_COMPTIME = TABLE[1].is_none() and TABLE[0].unwrap().len == 2;

        test "globals" {
            @expect(g_none.is_none());
            @expect(*g_some.unwrap() == 7);
            g_none = g_some;
            g_some = .none;
            @expect(*g_none.unwrap() == 7 and g_some.is_none());
        }

        test "constants" {
            @expect(AT_COMPTIME);
            @expect(TABLE[0].unwrap().len == 2);
            @expect(TABLE[1].is_none());
            @expect(TABLE[2].is_some() and TABLE[2].unwrap().len == 0);
            @expect(PAIRS[0].is_none());
            @expect(PAIRS[1].unwrap().n == 4 and *PAIRS[1].unwrap().r == 7);
            let mut i: usize = 0;
            i += 1;
            @expect(TABLE[i].is_none() and PAIRS[i].is_some());
        }
    )") == 0);
}

TEST_CASE("A union laid out as one pointer is passed and returned by value") {
    CHECK(helpers::compile_and_run(R"(
        const Option = builtin.Option;
        const Unary = extern fn(x: i32): i32;
        const read = fn(p: Option(&i32)): i32 { return if (p) |v| *v else 12; };
        const read_c = fn(p: Option(&i32)) callconv(.c): i32 { return if (p) |v| *v else 12; };
        const pick = fn(p: &i32, take: bool) callconv(.c): Option(&i32) {
            if (take) return .some(p);
            return .none;
        };
        const apply = fn(f: Option(Unary), x: i32): i32 { return if (f) |g| g(x) else -1; };
        const twice = fn(x: i32) callconv(.c): i32 { return x * 2; };
        const relay = fn(p: Option(&i32)): Option(&i32) { return p; };
        pub const main = fn(): i32 {
            let x: i32 = 7;
            if (read(.some(&x)) != 7 or read(.none) != 12) return 1;
            if (read_c(.some(&x)) != 7 or read_c(.none) != 12) return 2;
            if (pick(&x, false).is_some() or *pick(&x, true).unwrap() != 7) return 3;
            if (apply(.some(twice), 21) != 42 or apply(.none, 21) != -1) return 4;
            let held = relay(.some(&x));
            if (read(held) != 7 or read(relay(.none)) != 12) return 5;
            return 0;
        };
    )") == 0);
}

} // namespace ghoti::tests
