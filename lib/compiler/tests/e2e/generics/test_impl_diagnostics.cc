#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

// Impl and interface rules the discovery pass found unenforced
namespace ghoti::tests {

TEST_CASE(
    "A duplicate impl member is reported though the type's own member is the one read (#576)") {
    CHECK(helpers::raised(R"(
        const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
        impl A { pub const f = fn(&self): i32 { return 2; }; }
        impl A { pub const f = fn(&self): i32 { return 3; }; }
        pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f() * 10 + A.f(&a); };
    )",
                          sema::error::DUPLICATE_MEMBER));
}

TEST_CASE("A bare call to a method two interfaces give a type is ambiguous (#577)") {
    constexpr std::string_view both{R"(
        const I1 = interface { pub const f = fn(&self): i32; };
        const I2 = interface { pub const f = fn(&self): i32; };
        const A = struct { a: i32 };
        impl I2 for A { pub const f = fn(&self): i32 { return 2; }; }
        impl I1 for A { pub const f = fn(&self): i32 { return 1; }; }
    )"};
    CHECK(helpers::raised(std::string{both} +
                              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f(); };",
                          sema::error::AMBIGUOUS_METHOD));
    CHECK(helpers::raised(std::string{both} + R"(
        const g = fn(x: &impl (I1 + I2)): i32 { return x.f(); };
        pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(&a); };
    )",
                          sema::error::AMBIGUOUS_METHOD));
    // Through a `dyn` the interface is chosen, so the call resolves
    CHECK(helpers::compile_and_run(std::string{both} + R"(
        pub const main = fn(): i32 { let a = A{ .a = 1 }; let d: &dyn I1 = &a; return d.f(); };
    )") == 1);
}

TEST_CASE("`I.f(x)` calls the `f` of `x`'s impl of the interface `I`") {
    constexpr std::string_view both{R"(
        const I1 = interface { pub const f = fn(&self, k: i32): i32; };
        const I2 = interface { pub const f = fn(&self, k: i32): i32; pub const g = fn(&self): i32 { return 5; }; };
        const A = struct { a: i32 };
        impl I2 for A { pub const f = fn(&self, k: i32): i32 { return 2 * k; }; }
        impl I1 for A { pub const f = fn(&self, k: i32): i32 { return self.a + k; }; }
        impl I1 for u8 { pub const f = fn(&self, k: i32): i32 { return @as(i32, *self) * k; }; }
    )"};
    CHECK(helpers::compile_and_run(std::string{both} + R"(
        const call = fn(x: &auto): i32 where @TypeOf(*x): I1 { return I1.f(x, 3); };
        pub const main = fn(): i32 {
            let a = A{ .a = 1 };
            let b: u8 = 4;
            return I1.f(&a, 10) + I2.f(a, 20) + I2.g(&a) + call(&a) + call(&b);
        };
    )") == 11 + 40 + 5 + 4 + 12);
    CHECK(helpers::raised(std::string{both} + R"(
        pub const main = fn(): i32 { let b: u16 = 4; return I1.f(&b, 1); };
    )",
                          sema::error::NON_CALLABLE_EXPRESSION));
}

TEST_CASE("`I.f` picks its interface's method through `dyn`, defaults, bounds and as a value") {
    CHECK(helpers::compile_and_run(R"(
        const I1 = interface { pub const f = fn(&self, k: i32 = 3): i32; };
        const I2 = interface { pub const f = fn(&self, k: i32 = 5): i32; };
        const J = interface : I1 { pub const g = fn(&self): i32; };
        const A = struct { a: i32 };
        impl I1 for A { pub const f = fn(&self, k: i32): i32 { return self.a + k; }; }
        impl I2 for A { pub const f = fn(&self, k: i32): i32 { return 100 * k; }; }
        impl J for A { pub const g = fn(&self): i32 { return 0; }; }

        const both = fn(x: &impl (I1 + I2)): i32 { return I1.f(x, 1) + I2.f(x, 1); };
        const apply = fn(h: impl Fn(x: &A, k: i32): i32, a: &A): i32 { return h(a, 2); };
        pub const main = fn(): i32 {
            let a = A{ .a = 1 };
            let d: &dyn I1 = &a;
            let e: &dyn J = &a;
            let h = I2.f;
            let total = I1.f(d, 1) + I1.f(e, 2)  // 2 + 3
                + I1.f(&a) + I2.f(&a) * 0           // 4 (I1's default, not I2's)
                + both(&a) % 100                    // 2
                + apply(I1.f, &a)                   // 3
                + h(&a, 0);                         // 0
            return total;
        };
    )") == 2 + 3 + 4 + 2 + 3);
    // Defaults come from the named interface even where another gives a different one
    CHECK(helpers::compile_and_run(R"(
        const I1 = interface { pub const f = fn(&self, k: i32 = 3): i32; };
        const I2 = interface { pub const f = fn(&self, k: i32 = 5): i32; };
        const A = struct { a: i32 };
        impl I1 for A { pub const f = fn(&self, k: i32): i32 { return k; }; }
        impl I2 for A { pub const f = fn(&self, k: i32): i32 { return 10 * k; }; }
        pub const main = fn(): i32 { let a = A{ .a = 1 }; return I1.f(&a) + I2.f(&a); };
    )") == 3 + 50);
    // A bound that doesn't give the interface is reported in the generic's check
    CHECK(helpers::raised(R"(
        const I1 = interface { pub const f = fn(&self): i32; };
        const I2 = interface { pub const f = fn(&self): i32; };
        const A = struct { a: i32 };
        impl I1 for A { pub const f = fn(&self): i32 { return 1; }; }
        impl I2 for A { pub const f = fn(&self): i32 { return 2; }; }
        const only = fn(comptime T: type, x: &T): i32 where T: I2 { return I1.f(x); };
        pub const main = fn(): i32 { let a = A{ .a = 0 }; return only(A, &a); };
    )",
                          sema::error::BODY_EXCEEDS_BOUNDS));
}

TEST_CASE("An impl names its interface's defaulted associated constant (#578)") {
    CHECK(helpers::compile_and_run(R"(
        const It = interface { const N: usize = 4; pub const next = fn(&self): usize; };
        const C = struct { i: u8 };
        impl It for C { pub const next = fn(&self): usize { return N; }; }
        pub const main = fn(): i32 { let c = C{ .i = 0 }; return @intCast(c.next() + C.N); };
    )") == 8);
    // One the impl overrides is the impl's
    CHECK(helpers::compile_and_run(R"(
        const It = interface { const N: usize = 4; pub const next = fn(&self): usize; };
        const C = struct { i: u8 };
        impl It for C { const N: usize = 9; pub const next = fn(&self): usize { return N; }; }
        pub const main = fn(): i32 { let c = C{ .i = 0 }; return @intCast(c.next() + C.N); };
    )") == 18);
    CHECK(helpers::raised(R"(
        const It = interface { const N: usize = 4; pub const next = fn(&self): usize; };
        const C = struct { i: u8 };
        impl It for C { pub const next = fn(&self): usize { return M; }; }
        pub const main = fn(): i32 { let c = C{ .i = 0 }; return @intCast(c.next()); };
    )",
                          sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("An impl for a builtin type dispatches through `impl` bounds and `dyn` (#579)") {
    CHECK(helpers::compile_and_run(R"(
        const Sh = interface { pub const v = fn(&self): i32; };
        impl Sh for i32 { pub const v = fn(&self): i32 { return self + 1; }; }
        const st = fn(d: &impl Sh): i32 { return d.v(); };
        const dy = fn(d: &dyn Sh): i32 { return d.v(); };
        pub const main = fn(): i32 { let x: i32 = 4; return x.v() + st(&x) + dy(&x); };
    )") == 15);
}

TEST_CASE("`@Struct` checks its fields like a written struct (#580)") {
    CHECK(helpers::raised(R"(
        const P = @Struct(&.{ .{ .name = "x", .type = i32 }, .{ .name = "x", .type = i32 } });
        pub const main = fn(): i32 { return @intCast(@typeInfo(P).@"struct".fields.len); };
    )",
                          sema::error::DUPLICATE_FIELD));
    helpers::expect_compile_error(R"(
        const P = @Struct(&.{ .{ .name = "", .type = i32 } });
        pub const main = fn(): i32 { return @intCast(@typeInfo(P).@"struct".fields.len); };
    )");
    helpers::expect_compile_error(R"(
        const P = @Struct(&.{ .{ .name = "x", .type = noreturn } });
        pub const main = fn(): i32 { return @intCast(@typeInfo(P).@"struct".fields.len); };
    )");
}

TEST_CASE("An untagged union's other field reads the same bytes at compile time (#581)") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(void) { a: u32, b: f32 };
        const f = fn(): u32 { let u: U = .{ .b = 1.0 }; return u.a; };
        const G = f();
        pub const main = fn(): i32 { return if (G == 0x3f800000 and f() == G) 0 else 1; };
    )") == 0);
}

TEST_CASE("A private field is written only from its module, as it is read (#582)") {
    constexpr std::string_view other{"pub const S = struct { pub a: i32, b: i32 = 0 };"};
    CHECK(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { let s: p.S = .{ .a = 1, .b = 5 }; return s.a; };
    )",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          {helpers::mock_file{"p.gh", other, "p"}}));
    // Its default still fills it from outside
    CHECK_FALSE(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { let s: p.S = .{ .a = 1 }; return s.a; };
    )",
                                sema::error::ILLEGAL_PRIVATE_ACCESS,
                                {helpers::mock_file{"p.gh", other, "p"}}));
}

TEST_CASE("A type made by a call keeps its fields and members private to its module") {
    constexpr std::string_view other{R"(
        pub const Box = fn(comptime T: type): type {
            return struct {
                pub shown: T,
                hidden: T,
                pub const make = fn(x: T): @This() { return .{ .shown = x, .hidden = x }; };
                const secret = fn(self): T { return self.hidden; };
                pub const peek = fn(self): T { return self.secret(); };
            };
        };
    )"};
    const std::vector          files{helpers::mock_file{"p.gh", other, "p"}};
    CHECK(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { return p.Box(i32).make(1).hidden; };
    )",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          files));
    CHECK(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { return p.Box(i32).make(1).secret(); };
    )",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          files));
    CHECK(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { let b: p.Box(i32) = .{ .shown = 1, .hidden = 2 }; return b.shown; };
    )",
                          sema::error::ILLEGAL_PRIVATE_ACCESS,
                          files));
    // What it marks `pub`, and its own methods reading the rest, still work from outside
    CHECK_FALSE(helpers::raised(R"(
        import "p.gh" as p;
        pub const main = fn(): i32 { let b = p.Box(i32).make(1); return b.shown + b.peek(); };
    )",
                                sema::error::ILLEGAL_PRIVATE_ACCESS,
                                files));
}

TEST_CASE("An impl whose target fails to evaluate leaves other types' impl lookups alone") {
    const auto found{helpers::analysis_diagnostics(R"(
        const Bad = @as(type, 5);
        impl Bad { pub const f = fn(): i32 { return 1; }; }
        const Good = struct {
            x: i32,
            pub const get = fn(self): i32 { return self.x; };
        };
        pub const main = fn(): i32 {
            let g = Good{ .x = 7 };
            let b: bool = g.get();
            return if (b) 1 else 0;
        };
    )")};
    REQUIRE(found.errors.size() == 2);
    CHECK(std::ranges::all_of(
        found.errors, [](const auto& d) { return d.get_error() == sema::error::TYPE_MISMATCH; }));
    // One at the impl's target, one at the method's misused result
    const auto on_line{[&](usize line) {
        return std::ranges::any_of(found.errors, [&](const auto& d) {
            return d.location() && d.location()->line == line;
        });
    }};
    CHECK(on_line(1));
    CHECK(on_line(9));
}

TEST_CASE("An impl of a declaration whose initializer looks up members isn't a cycle") {
    // `Option(i32).empty` scans `Option`'s impls while `P` is still resolving
    CHECK(helpers::compile_and_run(R"(
        const P = blk: {
            const o: builtin.Option(i32) = .none;
            _ = o;
            break :blk struct { x: i32 };
        };
        impl P { pub const get = fn(self): i32 { return self.x; }; }
        pub const main = fn(): i32 { let p: P = .{ .x = 7 }; return p.get(); };
    )") == 7);

    // `@Struct`'s field descriptors default through `Option`, so a built type takes an impl
    CHECK(helpers::compile_and_run(R"(
        const Point = @Struct(&.{
            .{ .name = "x", .type = i32 },
            .{ .name = "y", .type = i32 },
            .{ .name = "z", .type = i32, .default_value = .some(@ptrCast(^opaque, ^1)) },
        });
        impl Point { pub const sum = fn(self): i32 { return self.x + self.y + self.z; }; }
        pub const main = fn(): i32 { let p: Point = .{ .x = 2, .y = 9 }; return p.sum(); };
    )") == 12);

    // Skipped while resolving, the impl still applies to the type the declaration names, even
    // one whose own members the initializer reads
    CHECK(helpers::compile_and_run(R"(
        const Q = struct {
            x: i32,
            pub const zero = fn(): i32 { return 0; };
        };
        const P = blk: {
            _ = Q.zero();
            break :blk Q;
        };
        impl P { pub const get = fn(self): i32 { return self.x; }; }
        pub const main = fn(): i32 { let q = Q{ .x = 7 }; return q.get(); };
    )") == 7);
}

} // namespace ghoti::tests
