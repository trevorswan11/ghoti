#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("an Option(type)'s methods run at compile time from runtime code (#806)") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime n: i32): type { return struct { pub const value = n; }; };
        const find = fn(comptime yes: bool): builtin.Option(type) {
            if comptime (yes) return .some(Box(4));
            return .none;
        };
        pub const main = fn(): i32 {
            const hit = find(true);
            const miss = find(false);
            if (!hit.is_some() or !miss.is_none()) return 1;
            if (hit.unwrap().value != 4 or hit.expect("there").value != 4) return 2;
            if (miss.unwrap_or(Box(7)).value != 7) return 3;
            if comptime (!hit.is_some()) return 4;
            return 42;
        };
    )") == 42);
}

TEST_CASE("an Option(type) compares and unwraps through captures") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime n: i32): type { return struct { pub const value = n; }; };
        const find = fn(comptime yes: bool): builtin.Option(type) {
            if comptime (yes) return .some(Box(4));
            return .none;
        };
        pub const main = fn(): i32 {
            if (find(true) != find(true) or find(true) == find(false)) return 1;
            if comptime (find(true)) |B| {
                if (B.value != 4) return 2;
            } else {
                return 3;
            }
            if (find(false)) |_| return 4;
            const n = if (find(true)) |B| B.value else 0;
            return n + 38;
        };
    )") == 42);
}

TEST_CASE("an Option(type) passes through functions that aren't generic") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime n: i32): type { return struct { pub const value = n; }; };
        const find = fn(comptime yes: bool): builtin.Option(type) {
            if comptime (yes) return .some(Box(4));
            return .none;
        };
        const relay = fn(): builtin.Option(type) {
            const got = find(true);
            if comptime (got.is_none()) return .none;
            return .some(got.unwrap());
        };
        const n_of = fn(comptime o: builtin.Option(type)): i32 {
            if comptime (o) |B| return B.value;
            return -1;
        };
        pub const main = fn(): i32 {
            if (n_of(find(false)) != -1) return 1;
            return relay().unwrap().value + n_of(relay()) + 34;
        };
    )") == 42);
}

TEST_CASE("an Option of a runtime type still runs at runtime") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(x: i32): builtin.Option(i32) {
            if (x > 0) return .some(x);
            return .none;
        };
        pub const main = fn(): i32 {
            let a = pick(40);
            if (!a.is_some() or pick(-1).is_some()) return 1;
            if (a) |v| return v + 2;
            return 3;
        };
    )") == 42);
}

TEST_CASE("A `let` of a type only compile time has binds its value as a `const` does (#1094)") {
    CHECK(helpers::compile_and_run(R"(
        const Option = builtin.Option;
        pub const main = fn(): i32 {
            let a: Option(comptime_int) = .some(1);
            let b: Option(auto) = .none;
            let c: Option(comptime_int) = .{ .some = 30 };
            let t: Option(type) = .some(u16);
            let size: i32 = @intCast(@sizeOf(t.unwrap()));
            return a.unwrap() + b.unwrap_or(4) + match (c) { .some(|v|) => v, .none => 0 } + size + 5;
        };
    )") == 42);
}

TEST_CASE("A defaulted parameter of a compile-time-only type is read by a later default (#1094)") {
    CHECK(helpers::compile_and_run(R"(
        const Option = builtin.Option;
        const g = fn(a: Option(auto) = .none, b: i32 = a.unwrap_or(4)): i32 {
            return a.unwrap_or(1) * 10 + b;
        };
        const w = fn(): auto {
            let a: Option(auto) = .none;
            let b: i32 = a.unwrap_or(4);
            return g(a, b);
        };
        pub const main = fn(): i32 { return g() + g(.some(2)) * 2 + w() - 72; };
    )") == 0);
}

TEST_CASE("A runtime value can't initialize a `let` of a type only compile time has") {
    CHECK(helpers::raised(R"(
        const read = fn(): i32 { return 3; };
        pub const main = fn(): i32 {
            let x = read();
            let a: builtin.Option(comptime_int) = .some(x);
            return a.unwrap();
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
