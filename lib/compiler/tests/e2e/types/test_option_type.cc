#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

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

} // namespace ghoti::tests
