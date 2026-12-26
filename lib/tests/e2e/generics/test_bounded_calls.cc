#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

// A call on a value whose type a bound names takes the method from the bound (#1557)
namespace ghoti::tests {

namespace {

// `A` has an `f` from two interfaces, so only a bound says which is meant
constexpr std::string_view TWO{R"(
const I1 = interface { pub const f = fn(&self): i32; };
const I2 = interface { pub const f = fn(&self): i32; };
const Sub = interface : I1 { pub const g = fn(&self): i32 { return self.f() * 10; }; };
const A = struct { a: i32 };
impl I1 for A { pub const f = fn(&self): i32 { return self.a; }; }
impl I2 for A { pub const f = fn(&self): i32 { return 100; }; }
impl Sub for A {}
)"};

[[nodiscard]] auto run(std::string_view prelude, std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{prelude} + std::string{body});
}

} // namespace

TEST_CASE("Each kind of bound picks its interface's method in an instance") {
    const auto generic{GENERATE(
        // The bound on a type parameter, by value and through the type
        std::string_view{"const g = fn(comptime T: type, x: &T): i32 where T: I1 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(A, a); };"},
        std::string_view{
            "const g = fn(comptime T: type, x: &T): i32 where T: I1 { return T.f(x); };"
            "const call = fn(a: &A): i32 { return g(A, a); };"},
        std::string_view{"const g = fn(comptime T: type, x: T): i32 where T: I1 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(A, *a); };"},
        std::string_view{"const g = fn(comptime T: type, x: ^T): i32 where T: I1 { return x.f(); };"
                         "const call = fn(a: &A): i32 { let b = *a; return g(A, ^b); };"},
        // Bounds on `auto` and `impl` parameters
        std::string_view{"const g = fn(x: &auto): i32 where @TypeOf(*x): I1 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(a); };"},
        std::string_view{"const g = fn(x: &impl I1): i32 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(a); };"},
        std::string_view{"const g = fn(x: impl I1): i32 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(*a); };"},
        // What the interface requires counts too
        std::string_view{"const g = fn(x: &impl Sub): i32 { return x.f(); };"
                         "const call = fn(a: &A): i32 { return g(a); };"})};
    CHECK(run(TWO,
              std::string{generic} +
                  "pub const main = fn(): i32 { let a = A{ .a = 7 }; return call(&a); };") == 7);
}

TEST_CASE("A bound around a declaration holds in its body") {
    SECTION("a type constructor's methods") {
        CHECK(run(TWO, R"(
const Box = fn(comptime T: type): type where T: I1 {
    return struct { v: T, pub const get = fn(&self): i32 { return self.v.f(); }; };
};
pub const main = fn(): i32 { let b = Box(A){ .v = .{ .a = 7 } }; return b.get(); };
)") == 7);
    }

    SECTION("a parameterized impl's methods") {
        CHECK(run(TWO, R"(
const Box = fn(comptime T: type): type { return struct { v: T }; };
impl(T: type) Box(T) where T: I1 { pub const get = fn(&self): i32 { return self.v.f(); }; }
pub const main = fn(): i32 { let b = Box(A){ .v = .{ .a = 7 } }; return b.get(); };
)") == 7);
    }

    SECTION("a method's own `where` clause") {
        CHECK(run(TWO, R"(
const Box = fn(comptime T: type): type {
    return struct { v: T, pub const get = fn(&self): i32 where T: I1 { return self.v.f(); }; };
};
pub const main = fn(): i32 { let b = Box(A){ .v = .{ .a = 7 } }; return b.get(); };
)") == 7);
    }

    SECTION("closures, nested functions and local types") {
        CHECK(run(TWO, R"(
const g = fn(comptime T: type, x: &T): i32 where T: I1 {
    const Holder = struct { at: &T, pub const get = fn(&self): i32 { return self.at.f(); }; };
    const nested = fn(y: &T): i32 { return y.f(); };
    let closure = fn(): i32 { return x.f(); };
    let held = Holder{ .at = x };
    return nested(x) + closure() * 2 + held.get() * 4;
};
pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(A, &a); };
)") == 49);
    }

    SECTION("a generator's body") {
        CHECK(run(TWO, R"(
const g = gen fn(comptime T: type, x: ^T): i32 where T: I1 { yield x.f(); yield x.f() + 1; };
pub const main = fn(): i32 {
    let a = A{ .a = 7 };
    let mut total: i32 = 0;
    let mut it = g(A, ^a);
    while (it.next()) |v| { total += v; }
    return total;
};
)") == 15);
    }

    SECTION("an async function's body") {
        CHECK(run(TWO, R"(
const wake = fn(_: ^mut opaque, _: usize) callconv(.c): void {};
const g = async fn(comptime T: type, x: ^T): i32 where T: I1 { return x.f(); };
pub const main = fn(): i32 {
    let a = A{ .a = 7 };
    let mut woken = false;
    let mut cx: builtin.Context = .{
        .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut woken), .wake_fn = wake },
    };
    let mut running = g(A, ^a);
    match (running.poll(&mut cx)) {
        .ready(|v|) => return v,
        .pending => return 1,
    }
};
)") == 7);
    }

    SECTION("compile time") {
        CHECK(run(TWO, R"(
const g = fn(comptime T: type, x: &T): i32 where T: I1 { return x.f(); };
const N = g(A, &A{ .a = 7 });
pub const main = fn(): i32 { return N; };
)") == 7);
    }
}

TEST_CASE("Default arguments come from the bound's interface") {
    CHECK(helpers::compile_and_run(R"(
const I1 = interface { pub const f = fn(&self, k: i32 = 3): i32; };
const I2 = interface { pub const f = fn(&self, k: i32 = 50): i32; };
const A = struct { a: i32 };
impl I1 for A { pub const f = fn(&self, k: i32): i32 { return self.a + k; }; }
impl I2 for A { pub const f = fn(&self, k: i32): i32 { return k; }; }
const g = fn(x: &impl I1): i32 { return x.f() + x.f(1); };
pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(&a); };
)") == 18);
}

TEST_CASE("A bound reaches a blanket impl over its interface's parameter") {
    CHECK(helpers::compile_and_run(R"(
const Clone = interface { pub const clone = fn(&self): @This(); };
const CloneIn = fn(comptime Cx: type): type {
    return interface { pub const clone_in = fn(&self, cx: Cx): @This(); };
};
impl(T: type, Cx: type) CloneIn(Cx) for T where T: Clone {
    pub const clone_in = fn(&self, _: Cx): T { return self.clone(); };
}
const A = struct { a: i32 };
impl Clone for A { pub const clone = fn(&self): A { return .{ .a = self.a + 1 }; }; }
const dup = fn(comptime T: type, x: &T, n: u8): T where T: CloneIn(u8) { return x.clone_in(n); };
pub const main = fn(): i32 { let a = A{ .a = 7 }; return dup(A, &a, 0).a; };
)") == 8);
}

TEST_CASE("A bounded pointer's method isn't the one of what it points to") {
    CHECK(helpers::compile_and_run(R"(
const I = interface { pub const f = fn(&self): i32; };
const A = struct { a: i32, pub const f = fn(&self): i32 { return 100; }; };
impl I for ^A { pub const f = fn(&self): i32 { return (**self).a; }; }
const g = fn(comptime T: type, x: T): i32 where T: I { return x.f(); };
pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(^A, ^a); };
)") == 7);
}

TEST_CASE("Two bounds with one method name need the interface named, unless it's one function") {
    CHECK(helpers::raised(
        std::string{TWO} +
            "const g = fn(comptime T: type, x: &T): i32 where T: I1 + I2 { return x.f(); };"
            "pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(A, &a); };",
        sema::error::AMBIGUOUS_METHOD));

    // The type's own function meets both
    CHECK(helpers::compile_and_run(R"(
const I1 = interface { pub const f = fn(&self): i32; };
const I2 = interface { pub const f = fn(&self): i32; };
const A = struct { a: i32, pub const f = fn(&self): i32 { return self.a; }; };
impl I1 for A {}
impl I2 for A {}
const g = fn(x: &impl (I1 + I2)): i32 { return x.f(); };
pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(&a); };
)") == 7);
}

TEST_CASE("Without a bound, two interfaces' methods of one name stay ambiguous") {
    CHECK(helpers::raised(std::string{TWO} + R"(
const g = fn(x: &auto): i32 { return x.f(); };
pub const main = fn(): i32 { let a = A{ .a = 7 }; return g(&a); };
)",
                          sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("What the language calls for itself is its interface's, whatever shares the name") {
    SECTION("comparison operators") {
        CHECK(helpers::compile_and_run(R"(
const Other = interface {
    pub const eq = fn(&self, other: &@This()): bool;
    pub const partial_cmp = fn(&self, other: &@This()): builtin.Option(builtin.Order);
    pub const cmp = fn(&self, other: &@This()): builtin.Order;
};
const C = struct { n: i32 };
impl builtin.PartialEquatable for C {}
impl builtin.Equatable for C {}
impl builtin.PartialComparable for C {}
impl builtin.Comparable for C {}
impl Other for C {
    pub const eq = fn(&self, _: &C): bool { return false; };
    pub const partial_cmp = fn(&self, _: &C): builtin.Option(builtin.Order) { return .none; };
    pub const cmp = fn(&self, _: &C): builtin.Order { return .eq; };
}
pub const main = fn(): i32 {
    let a = C{ .n = 1 };
    let b = C{ .n = 2 };
    if (a == a and a != b and a < b and b >= a) { return 7; }
    return 1;
};
)") == 7);
    }

    SECTION("an awaited future") {
        CHECK(helpers::compile_and_run(R"(
const Other = interface { pub const poll = fn(&mut self): i32; };
const wake = fn(_: ^mut opaque, _: usize) callconv(.c): void {};
const F = struct { n: i32 };
impl builtin.Future for F {
    const Output = i32;
    pub const poll = fn(&mut self, _: &mut builtin.Context): builtin.Poll(i32) {
        return .{ .ready = self.n };
    };
    pub const poll_cancel =
        fn(&mut self, _: &mut builtin.Context): builtin.Poll(builtin.Option(i32)) {
            return .{ .ready = .none };
        };
}
impl Other for F { pub const poll = fn(&mut self): i32 { return 100; }; }
const g = async fn(comptime T: type, x: T): i32 where T: builtin.Future(Output = i32) {
    return (move x).await;
};
pub const main = fn(): i32 {
    let mut woken = false;
    let mut cx: builtin.Context = .{
        .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut woken), .wake_fn = wake },
    };
    let mut running = g(F, F{ .n = 7 });
    match (running.poll(&mut cx)) {
        .ready(|v|) => return v,
        .pending => return 1,
    }
};
)") == 7);
    }

    SECTION("the exit code of `main`") {
        CHECK(helpers::compile_and_run(R"(
const Other = interface { pub const to_exit_code = fn(&self): i32; };
const C = struct { n: i32 };
impl builtin.ExitCode for C { pub const to_exit_code = fn(&self): i32 { return self.n; }; }
impl Other for C { pub const to_exit_code = fn(&self): i32 { return 100; }; }
pub const main = fn(): C { return .{ .n = 7 }; };
)") == 7);
    }
}

TEST_CASE("A bound's associated items are the bound's") {
    CHECK(helpers::compile_and_run(R"(
const I1 = interface { Item: type; const N: i32; };
const I2 = interface { Item: type; const N: i32; };
const A = struct { a: i32 };
impl I1 for A { const Item = u8; const N: i32 = 7; }
impl I2 for A { const Item = u64; const N: i32 = 100; }
const g = fn(comptime T: type): i32 where T: I1 { return T.N + @intCast(@sizeOf(T.Item)); };
pub const main = fn(): i32 { return g(A); };
)") == 8);
}

} // namespace ghoti::tests
