#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

using sema::error;

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

auto check_match(std::string_view text) -> void {
    const auto outcome{built_source(text)};
    CHECK(outcome.built);
}

} // namespace

TEST_CASE("`@embed` is a file's bytes as a constant array") {
    tempfile embedded{"ghoti_uir_embed"};
    {
        std::ofstream out{embedded.path};
        out << "UirEmbed";
    }

    const auto path{embedded.path.generic_string()};
    check_match(fmt::format(R"(
        pub const main = fn(): i32 {{
            let a = @embed("{0}");
            let b = @embed("{0}");
            return @intCast(i32, a.len + b.len);
        }};
    )",
                            path));

    const auto missing{helpers::analyze_rejected(R"(const data = @embed("/no/such/file.bin");)")};
    CHECK(missing.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK(missing.messages().front().starts_with("failed to read embedded file"));
}

TEST_CASE("`@dynCast` gives a `dyn` object as an `Option` of a reference to its type") {
    check_match(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        const bump = fn(w: &mut dyn N): i32 {
            let .some(|c|) = @dynCast(Cell, w) else return 0;
            c.n = c.n + 1;
            let read: builtin.Option(&Cell) = @dynCast(w);
            return read.unwrap().n;
        };
        pub const main = fn(): i32 {
            let mut cell = Cell{ .n = 41 };
            return bump(&mut cell);
        };
    )");

    const auto run{helpers::analyze_rejected(R"(
        const f = fn(x: &i32): i32 { _ = @dynCast(i32, x); return 0; };
    )")};
    CHECK(run.codes() == std::vector{error::TYPE_MISMATCH});
}

TEST_CASE("`@dynCast` rejects a type the `dyn` can never hold") {
    const auto none{helpers::analyze_rejected(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        const f = fn(w: &dyn N): bool { return @dynCast(i32, w).is_some(); };
    )")};
    CHECK(none.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(none.messages().front().contains("`i32` does not implement `N`"));

    // The old form named a pointer, and is pointed at the new one
    const auto old{helpers::analyze_rejected(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        const f = fn(w: &dyn N): bool { return @dynCast(^Cell, w).is_some(); };
    )")};
    CHECK(old.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(old.messages().front().contains("write `@dynCast(Cell, w)`"));

    const auto dyn{helpers::analyze_rejected(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const f = fn(w: &dyn N): bool { return @dynCast(dyn N, w).is_some(); };
    )")};
    CHECK(dyn.codes() == std::vector{error::TYPE_MISMATCH});
}

TEST_CASE("`@dynCast` keeps the source's mutability") {
    // A read-only `dyn` gives a read-only reference
    const auto written{helpers::analyze_rejected(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        const f = fn(w: &dyn N): void {
            let .some(|c|) = @dynCast(Cell, w) else return;
            c.n = 1;
        };
    )")};
    CHECK(written.codes() == std::vector{error::ASSIGNMENT_TO_CONST});

    const auto inferred{helpers::analyze_rejected(R"(
        const N = interface { pub const get = fn(&self): i32; };
        const Cell = struct { n: i32 };
        impl N for Cell { pub const get = fn(&self): i32 { return self.n; }; }
        const f = fn(w: &dyn N): void { let o: builtin.Option(&mut Cell) = @dynCast(w); _ = o; };
    )")};
    CHECK(inferred.codes() == std::vector{error::TYPE_MISMATCH});
}

TEST_CASE("`@typeInfo` of a generic function reflects the attributes no parameter decides") {
    DISCARD(helpers::analyze_accepted(R"(
        @[inline(.always), discardable, align(16)]
        const g = fn(comptime T: type, x: T): T { return x; };
        const pick = fn(comptime N: usize): usize {
            @branchHint(.cold);
            return N;
        };
        @[inline(if (N > 4) .never else .always)]
        const f = fn(comptime N: usize): usize {
            comptime { @assert(N > 4 or @typeInfo(f).function.inline_mode == .always); }
            return N;
        };
        comptime {
            @assert(@typeInfo(g).function.inline_mode == .always);
            @assert(@typeInfo(g).function.discardable);
            @assert(@typeInfo(g).function.alignment.unwrap() == 16);
            @assert(@typeInfo(pick).function.cold);
        }
        pub const main = fn(): i32 {
            let a = pick(2);
            let b = f(3);
            return g(i32, 1);
        };
    )"));

    const auto run{helpers::analyze_rejected(R"(
        @[inline(if (N > 4) .never else .always)]
        const f = fn(comptime N: usize): usize { return N; };
        comptime { @assert(@typeInfo(f).function.inline_mode == .always); }
    )")};
    CHECK(run.codes() == std::vector{error::ILLEGAL_ATTRIBUTE});
}

TEST_CASE("A global may hold the address of a value with no storage of its own") {
    check_match(R"(
        const S = struct { a: i32 };
        const N = &22;
        const R = &@as(i32, 5);
        const P = ^@as(i32, 7);
        const T = &S{ .a = 9 };
        const val: i32 = 10;
        const r_const: &i32 = &val;
        const read = fn(r: &i32): i32 { return r; };
        const ptr = fn(): ^i32 { return P; };
        pub const main = fn(): i32 {
            let same = ptr() == ptr();
            return 20 + N + read(R) + *ptr() + T.a + @as(i32, @intFromBool(same)) + r_const;
        };
    )");
}

TEST_CASE("A `dyn` call to a discardable interface method may be discarded") {
    DISCARD(helpers::analyze_accepted(R"(
        const Closer = interface { @[discardable] pub const close = fn(&self): i32; };
        const File = struct { fd: i32 };
        impl Closer for File { pub const close = fn(&self): i32 { return self.fd; }; }
        pub const main = fn(): i32 {
            let mut f: File = .{ .fd = 1 };
            let c: &dyn Closer = &f;
            c.close();
            return 0;
        };
    )"));
}

TEST_CASE("`auto` patterns take nested arrays and slices of arrays") {
    check_match(R"(
        const sum3 = fn(xs: [3]auto): i32 { return @intCast(i32, xs[0] + xs[1] + xs[2]); };
        const total = fn(xs: &mut [3]mut auto): i32 {
            xs[0] += 1;
            return @intCast(i32, xs[0] + xs[1] + xs[2]);
        };
        const sum = fn(xs: []auto): i64 {
            let mut t: i64 = 0;
            for (xs) |x| { t += x; }
            return t;
        };
        pub const main = fn(): i64 {
            let mut b: [3]mut u8 = .{ 1, 2, 3 };
            let a = [_]i32{ 1, 2, 3 };
            let t = total(&mut b) + sum3(b);
            return @as(i64, t) + sum(a[..]) + sum(&a);
        };
    )");
}

TEST_CASE("An untyped array literal meeting a scalar takes the vector it is used as") {
    check_match(R"(
        const V = @Vector(4, i32);
        pub const main = fn(): i32 {
            let a: V = .{ -3, 8, 15, -1 } * 2 - 1;
            return a[0] + a[3];
        };
    )");
}

TEST_CASE("Runtime arrays sliced to meet as a slice are sliced where they live") {
    check_match(R"(
        let mut flag: bool = true;
        let mut three: [3]i32 = .{ 1, 2, 3 };
        let mut five: [5]mut i32 = .{ 10, 20, 30, 40, 50 };
        const mk3 = fn(): [3]i32 { return .{ 1, 2, 3 }; };
        const mk5 = fn(): [5]i32 { return .{ 10, 20, 30, 40, 50 }; };
        pub const main = fn(): i32 {
            let a = if (flag) three[..] else five[..];
            let b = if (flag) mk3()[..] else mk5()[..];
            return @intCast(a.len + b.len);
        };
    )");
}

TEST_CASE("A pointer is truthy in `and`, `or` and `!`") {
    check_match(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 5;
            let mut p: ^i32 = ^x;
            let n: ^i32 = nullptr;
            let with_and: i32 = if (p and n == nullptr) 1 else 0;
            let with_or: i32 = if (n or p) 1 else 0;
            let none: i32 = if (!n) 100 else 0;
            return with_and * 10 + with_or + none;
        };
    )");

    const auto run{helpers::analyze_rejected("const f = fn(): bool { return !1; };")};
    CHECK(run.codes() == std::vector{error::OPERATOR_TYPE_MISMATCH});
}

TEST_CASE("An empty array is built at runtime") {
    check_match(R"(
        pub const main = fn(): void {
            let a = [_]i32{};
            for (a) |_| {}
        };
    )");
}

TEST_CASE("An `unroll for` leaves or repeats only through compile-time control flow") {
    check_match(R"(
        pub const main = fn(): i32 {
            let mut sum: i32 = 0;
            unroll for (0..5) |v| {
                if comptime (v == 2) { continue; }
                if comptime (v == 4) { break; }
                sum = sum + v;
            }
            return sum;
        };
    )");

    const auto run{helpers::analyze_rejected(R"(
        pub const main = fn(): i32 {
            let mut sum: i32 = 0;
            let mut stop: i32 = 3;
            unroll for (0..5) |v| {
                if (v == stop) { break; }
                sum = sum + v;
            }
            return sum;
        };
    )")};
    CHECK(run.codes() == std::vector{error::UNROLLED_LOOP_BREAK});
}

TEST_CASE("A returned reference is read before a branching right side") {
    check_match(R"(
        let mut G: i32 = 3;
        const P = struct { a: i32, pub const get = fn(&self): &i32 { return &self.a; }; };
        const g = fn(): ^mut i32 { return ^mut G; };
        pub const main = fn(): i32 { let p: P = .{ .a = 2 }; return p.get() + *g(); };
    )");
}

TEST_CASE("An `auto` field takes its default's type") {
    DISCARD(helpers::analyze_accepted(R"(
        const S = struct { a: auto = 42 };
        comptime { @assert(@TypeOf(S{}.a) == i32); }
    )"));

    const auto no_default{
        helpers::analyze_rejected("const S = struct { a: auto }; const s: S = .{};")};
    CHECK(no_default.codes() == std::vector{error::ILLEGAL_AUTO_USAGE});
    const auto in_union{
        helpers::analyze_rejected("const U = union(enum) { a: auto }; const u: U = .{ .a = 1 };")};
    CHECK(in_union.codes() == std::vector{error::ILLEGAL_AUTO_USAGE});
}

TEST_CASE("`*slice` takes an open end's length and looks through a `let`") {
    check_match(R"(
        pub const main = fn(): i32 {
            let mut arr: [5]mut u8 = .{ 1, 2, 3, 4, 5 };
            let mut m: [3]mut u8 = *arr[2..];
            m[0] = 10;
            let mut i: usize = 1;
            i += 1;
            let s = arr[i..][0..3];
            let c = *s;
            return m[0] + m[2] + c[1];
        };
    )");
}

TEST_CASE("`@field` with a literal name is assignable") {
    check_match(R"(
        const Point = struct {
            x: i32,
            let mut counter: i32 = 100;
        };
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 1 };
            @field(p, "x") = 10;
            @field(Point, "counter") = 50;
            return @field(Point, "counter") + Point.counter + p.x;
        };
    )");
}

TEST_CASE("A known value may narrow through `@as`, a runtime one may not") {
    check_match(R"(
        const POS: i32 = 42;
        pub const main = fn(): i32 {
            const u: u32 = POS;
            return @as(i32, u);
        };
    )");

    const auto run{
        helpers::analyze_rejected("pub const f = fn(x: usize): i64 { return @as(i64, x); };")};
    CHECK(run.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(run.messages().front() == "`@as` cannot narrow 'usize' to 'i64'; use `@intCast`");
}

TEST_CASE("A labeled block a known condition decides may break with a type") {
    DISCARD(helpers::analyze_accepted(R"(
        pub const main = fn(): i32 {
            return @intCast(i32, @sizeOf(blk: {
                if (1 + 1 == 2) { break :blk i32; } else { break :blk f64; }
            }));
        };
    )"));
}

TEST_CASE("A local `const` slice of a runtime array is rejected") {
    const auto run{helpers::analyze_rejected(R"(
        pub const main = fn(): i32 {
            let mut buf = [3]u8{ 1, 2, 3 };
            const s = buf[0..2];
            return @intCast(s.len);
        };
    )")};
    CHECK(run.codes() == std::vector{error::COMPTIME_MUT_NOT_FOLDABLE});
}

TEST_CASE("Type checker store and assignment validation") {
    SECTION("Valid variable assignment succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): void {
                let mut x: i32 = 0;
                x = 42;
            };
        )");
    }

    SECTION("Assignment with incompatible type fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: i32 = 0;
                x = true;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'bool' to 'i32' (conversion from 'bool' to "
                "'i32' maps false/true to 0/1; use @intFromBool for an explicit conversion)",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 16UZ}});
    }

    SECTION("Store through mutable pointer succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(p: ^mut i32): void {
                *p = 42;
            };
        )");
    }

    SECTION("Store through const pointer fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^i32): void {
                *p = 42;
            };
        )",
            sema::diagnostic{"Cannot assign to constant memory through pointer",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{2UZ, 16UZ}});
    }

    SECTION("Store incompatible type through pointer fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^mut i32): void {
                *p = true;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'bool' to 'i32' (conversion from 'bool' to "
                "'i32' maps false/true to 0/1; use @intFromBool for an explicit conversion)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 16UZ}});
    }

    SECTION("Allocating opaque variable fails with ILLEGAL_OPAQUE_TYPE") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: opaque = undefined;
            };
        )",
            sema::diagnostic{"An 'opaque' value has no size, so it can't be stored by value; "
                             "use a pointer to it instead",
                             sema::error::ILLEGAL_OPAQUE_TYPE,
                             std::pair{2UZ, 16UZ}});
    }

    SECTION("Indexed store through a mutable pointer succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(p: ^mut i32): void {
                p[0] = 42;
            };
        )");
    }

    SECTION("Indexed store through a const pointer fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^i32): void {
                p[0] = 42;
            };
        )",
            sema::diagnostic{"Cannot assign to an element of a non-mutable array or slice",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{2UZ, 16UZ}});
    }

    SECTION("Writing an element of a const-element array still fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut a: [4uz]i32 = [4uz]i32{0, 0, 0, 0};
                a[0] = 42;
            };
        )",
            sema::diagnostic{"Cannot assign to an element of a non-mutable array or slice",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{3UZ, 16UZ}});
    }

    SECTION("Copying a const-element array into mutable-element storage succeeds") {
        helpers::expect_accepted(R"(
            const make = fn(): [3]u8 { return [3]u8{1, 2, 3}; };
            const f = fn(): void {
                let arr: [3]u8 = .{1, 2, 3};
                let mut m: [3]mut u8 = arr;
                let mut n: [3]mut u8 = [3]u8{1, 2, 3};
                let mut k: [3]mut u8 = make();
                let h: [2][2]u8 = .{.{1, 2}, .{3, 4}};
                let mut g: [2]mut [2]mut u8 = h;
                m[0] = 10;
                n[0] = 1;
                k[0] = 1;
                g[0][0] = 1;
                m = arr;
            };
        )");
    }

    SECTION("Copying a mutable-element array into const-element storage succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): void {
                let mut m: [3]mut u8 = .{1, 2, 3};
                let c: [3]u8 = m;
            };
        )");
    }

    SECTION("Const-element array argument binds a mutable-element array parameter") {
        helpers::expect_accepted(R"(
            const g = fn(a: [3]mut u8): u8 { return a[0]; };
            const f = fn(): void {
                let arr: [3]u8 = .{1, 2, 3};
                _ = g(arr);
            };
        )");
    }

    SECTION("Array copy still rejects gaining pointee mutability through pointer elements") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^u8): void {
                let arr: [2]^u8 = .{p, p};
                let mut m: [2]mut ^mut u8 = arr;
            };
        )",
            sema::diagnostic{"Cannot assign '[2]^u8' to '[2]mut ^mut u8'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 44UZ}});
    }

    SECTION("Array copy still rejects gaining mutability through slice elements") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(s: []u8): void {
                let arr: [2][]u8 = .{s, s};
                let mut m: [2][]mut u8 = arr;
            };
        )",
            sema::diagnostic{"Cannot assign '[2][]u8' to '[2][]mut u8'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 41UZ}});
    }

    SECTION("Const-element array still does not coerce to a mutable-element slice") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut arr: [3]u8 = .{1, 2, 3};
                let s: []mut u8 = arr;
            };
        )",
            sema::diagnostic{"Cannot assign '[3]u8' to '[]mut u8'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 16UZ}});
    }
    SECTION("A reference where a pointer is expected is rejected with a `^` hint") {
        const auto expect_ref_to_ptr = [](std::string_view src, usize line, usize col, bool hint) {
            helpers::expect_diagnostics(
                src,
                sema::diagnostic{hint ? "A reference does not implicitly convert to a pointer "
                                        "(did you mean `^` instead of `&`?)"
                                      : "A reference does not implicitly convert to a pointer",
                                 sema::error::TYPE_MISMATCH,
                                 std::pair{line, col}});
        };

        SECTION("`let` and `let mut` declarations") {
            expect_ref_to_ptr(R"(
            const f = fn(): void {
                let mut x: i32 = 0;
                let p: ^mut i32 = &mut x;
            };
        )",
                              3,
                              34,
                              true);
            expect_ref_to_ptr(R"(
            const f = fn(): void {
                let mut x: i32 = 0;
                let mut p: ^i32 = &x;
            };
        )",
                              3,
                              34,
                              true);
        }

        SECTION("Assignment, call argument, and struct field initializer") {
            expect_ref_to_ptr(R"(
            const f = fn(p: ^mut i32): void {
                let mut x: i32 = 0;
                let mut q: ^i32 = p;
                q = &x;
            };
        )",
                              4,
                              20,
                              true);
            expect_ref_to_ptr(R"(
            const g = fn(q: ^i32): i32 { return *q; };
            const f = fn(): i32 {
                let x: i32 = 0;
                return g(&x);
            };
        )",
                              4,
                              25,
                              true);
            expect_ref_to_ptr(R"(
            const S = struct { p: ^i32 };
            const f = fn(): void {
                let x: i32 = 0;
                let s: S = .{ .p = &x };
            };
        )",
                              4,
                              35,
                              true);
        }

        SECTION("A reference-typed value that isn't a `&` expression gets no `^` hint") {
            expect_ref_to_ptr(R"(
            const f = fn(x: &i32): ^i32 { return x; };
        )",
                              1,
                              49,
                              false);
        }
    }
}

TEST_CASE("`[N][M]mut T` writes elements but not rows, and a constant global writes neither") {
    using sema::diagnostic;
    using sema::error::ASSIGNMENT_TO_CONST;
    using sema::error::TYPE_MISMATCH;
    const auto element{[] {
        return diagnostic{"Cannot assign to an element of a non-mutable array or slice",
                          ASSIGNMENT_TO_CONST};
    }};

    SECTION("A row of `[N][M]mut T` is not reassigned") {
        helpers::expect_diagnostics(R"(
            const f = fn(): void {
                let a: [3][2]mut u8 = undefined;
                a[1] = .{ 1, 2 };
            };
        )",
                                    element());
    }

    SECTION("An element of `[N]mut [M]T` is not written") {
        helpers::expect_diagnostics(R"(
            const f = fn(): void {
                let a: [3]mut [2]u8 = undefined;
                a[1][0] = 1;
            };
        )",
                                    element());
    }

    SECTION("A row of `[N][M]mut T` is not captured by mutable reference") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let a: [3][2]mut u8 = undefined;
                for (a) |&mut r| { r[0] = 1; }
            };
        )",
            diagnostic{"Cannot capture an immutable array or slice by mutable reference",
                       ASSIGNMENT_TO_CONST});
    }

    SECTION("A constant global's `[N]mut` field or row is read-only") {
        helpers::expect_diagnostics(R"(
            const S = struct { items: [2]mut u8 };
            const G: S = .{ .items = .{ 1, 2 } };
            const f = fn(): void { G.items[1] = 5; };
        )",
                                    element());
        helpers::expect_diagnostics(R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const f = fn(): void { H[1][0] = 5; };
        )",
                                    element());
        helpers::expect_diagnostics(
            R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const f = fn(): void { let s: []mut u8 = H[1][0..]; _ = s; };
        )",
            diagnostic{"Cannot assign '[]u8' to '[]mut u8'", TYPE_MISMATCH});
        helpers::expect_diagnostics(
            R"(
            const S = struct { items: [2]mut u8 };
            const G: S = .{ .items = .{ 1, 2 } };
            const f = fn(): void { for (G.items) |&mut x| { *x = 1; } };
        )",
            diagnostic{"Cannot capture an immutable array or slice by mutable reference",
                       ASSIGNMENT_TO_CONST});
    }
}

TEST_CASE("A view never gains `mut` elements its source doesn't have") {
    using sema::diagnostic;
    using sema::error::ASSIGNMENT_TO_CONST;
    using sema::error::TYPE_MISMATCH;
    const auto element{[] {
        return diagnostic{"Cannot assign to an element of a non-mutable array or slice",
                          ASSIGNMENT_TO_CONST};
    }};

    SECTION("A pointer, slice or reference doesn't convert to `mut` elements") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let a: [2][2]u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
                let p: ^[2][2]mut u8 = ^a;
                let s: [][2]mut u8 = a[0..];
                let r: &[2]mut u8 = &a[0];
                _ = p; _ = s; _ = r;
            };
        )",
            diagnostic{"Cannot assign '^[2][2]u8' to '^[2][2]mut u8'", TYPE_MISMATCH},
            diagnostic{"Cannot assign '[][2]u8' to '[][2]mut u8'", TYPE_MISMATCH},
            diagnostic{"Cannot assign '&[2]u8' to '&[2]mut u8'", TYPE_MISMATCH});
    }

    SECTION("A `&` or `^` capture of a row keeps the row's element mutability") {
        helpers::expect_diagnostics(R"(
            const f = fn(): void {
                let a: [2][2]u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
                for (a) |&row| { row[0] = 9; }
            };
        )",
                                    element());
        helpers::expect_diagnostics(R"(
            const f = fn(): void {
                let a: [2][2]u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
                match (a[0]) { |&row| => { row[0] = 9; } }
            };
        )",
                                    element());
    }

    SECTION("A view of a constant global has no `mut` elements") {
        helpers::expect_diagnostics(R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const f = fn(): void { let p = ^H; p[1][0] = 9; };
        )",
                                    element());
        helpers::expect_diagnostics(R"(
            const H: [2]mut u8 = .{ 1, 2 };
            const P = ^H;
            const f = fn(): void { P[0] = 9; };
        )",
                                    element());
        helpers::expect_diagnostics(R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const f = fn(): void { for (H) |&row| { row[0] = 9; } };
        )",
                                    element());
        helpers::expect_diagnostics(
            R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const f = fn(): void { let s: [][2]mut u8 = H[0..]; _ = s; };
        )",
            diagnostic{"Cannot assign '[][2]u8' to '[][2]mut u8'", TYPE_MISMATCH});
        helpers::expect_diagnostics(
            R"(
            const H: [2][2]mut u8 = .{ .{ 1, 2 }, .{ 3, 4 } };
            const S: [][2]mut u8 = &H;
        )",
            diagnostic{"A slice of `mut` elements can't view a known array, which nothing may "
                       "write; declare the array `let mut`",
                       ASSIGNMENT_TO_CONST});
    }

    SECTION("A constant global struct holding `mut` elements isn't viewed") {
        helpers::expect_diagnostics(
            R"(
            const S = struct { items: [2]mut u8 };
            const G: S = .{ .items = .{ 1, 2 } };
            const f = fn(): void { let p = ^G; _ = p; };
        )",
            diagnostic{"'S' has `mut` elements a view could write, and this one is in read-only "
                       "memory; read it by value or make the global `let mut`",
                       ASSIGNMENT_TO_CONST});
    }

    SECTION("A write through a read-only reference or pointer says which it went through") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(r: &[2]u8): void { *r = .{ 1, 1 }; };
        )",
            diagnostic{"Cannot assign to constant memory through reference", ASSIGNMENT_TO_CONST});
        helpers::expect_diagnostics(
            R"(
            const S = struct { x: u8 };
            const f = fn(p: ^S): void { p.x = 1; };
        )",
            diagnostic{"Cannot assign to a field of constant memory", ASSIGNMENT_TO_CONST});
    }
}

TEST_CASE("Reference-typed fields are allowed in plain structs and unions") {
    helpers::expect_accepted("const S = struct { r: &i32, m: &mut i32 };");
    helpers::expect_accepted("const U = union(enum) { r: &i32, n: i32 };");
}

TEST_CASE("A reference-typed field is rejected in an extern struct") {
    helpers::expect_diagnostics(
        "const S = extern struct { r: &i32 };",
        sema::diagnostic{"extern struct field 'r' cannot have a reference type; an 'extern' "
                         "aggregate has no ABI representation for references, so use a pointer",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 29UZ}});
}

TEST_CASE("A reference-typed field is rejected in an extern union") {
    helpers::expect_diagnostics(
        "const U = extern union { r: &mut i32 };",
        sema::diagnostic{"extern union field 'r' cannot have a reference type; an 'extern' "
                         "aggregate has no ABI representation for references, so use a pointer",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 28UZ}});
}

} // namespace ghoti::tests
