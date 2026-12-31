#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("a closed range for-loop sums its half-open interval") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut acc: i32 = 0;
            for (0..5) |i| { acc = acc + i; }
            return acc;
        };
    )") == 0 + 1 + 2 + 3 + 4);
}

TEST_CASE("a range for-loop endpoint may be a negative literal, and the capture is signed") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut acc: i32 = 0;
            for (-2..3) |i| { acc = acc + i; }
            return acc;
        };
    )") == -2 + -1 + 0 + 1 + 2);
}

TEST_CASE("`..` binds looser than arithmetic in a range endpoint") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 2;
            let mut acc: i32 = 0;
            for (n - 1..n * 3) |i| { acc = acc + i; }
            return acc;
        };
    )") == 1 + 2 + 3 + 4 + 5);
}

TEST_CASE("`arr[0..arr.len - 1]` groups the subtraction inside the range") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(s: []i32): i32 {
            let mut a: i32 = 0;
            for (s) |v| { a = a + v; }
            return a;
        };
        pub const main = fn(): i32 {
            let mut arr = [5uz]i32{1, 2, 3, 4, 100};
            return sum(arr[0uz..arr.len - 1uz]);
        };
    )") == 1 + 2 + 3 + 4);
}

TEST_CASE("`for (arr, 0..) |v, i|` enumerates: the sibling array bounds the open range") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut arr = [4uz]i32{10, 20, 30, 40};
            let mut acc: i32 = 0;
            for (arr, 0..) |v, i| { acc = acc + v + @intCast(i32, i); }
            return acc;
        };
    )") == (10 + 20 + 30 + 40) + (0 + 1 + 2 + 3));
}

TEST_CASE("an open-ended range for-loop with nothing to bound it is rejected") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let mut acc: i32 = 0;
            for (0..) |i| { acc = acc + i; if (i > 3) { break; } }
            return acc;
        };
    )");
}

TEST_CASE("a range over untyped bounds counts in `usize` and converts where every value fits") {
    CHECK(helpers::compile_and_run(R"(
        const take8 = fn(x: u8): i32 { return @as(i32, x); };
        pub const main = fn(): i32 {
            let a: [4]i32 = .{ 1, 2, 3, 4 };
            let mut s: i32 = 0;
            for (0..3) |i| { s += a[i] + a[i + 1]; s += i; }
            for (0..4) |i| { s += take8(i); }
            for (a, 0..) |x, i| { let k: i32 = i; s += k * x; }
            let n: i32 = 2;
            for (0..3) |i| { if (i < n) { s += 100; } }
            return s;
        };
    )") == (6 + 9 + 3) + 6 + 20 + 200);

    // A counter that can outgrow the target keeps its own type
    helpers::expect_compile_error(R"(
        const take8 = fn(x: u8): i32 { return @as(i32, x); };
        pub const main = fn(): i32 { let mut s: i32 = 0; for (0..300) |i| { s += take8(i); } return s; };
    )");
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 { for (0..3) |i| { let x = i; return x; } return 0; };
    )");
}

TEST_CASE("arithmetic of a range counter and an untyped constant keeps a range that converts") {
    SECTION("`i * 8` over `0..8` takes 0 through 56, which a `u64` or `u8` holds") {
        CHECK(helpers::compile_and_run(R"(
        const take8 = fn(x: u8): i32 { return @as(i32, x); };
        pub const main = fn(): i32 {
            let bytes: [8]u8 = .{ 1, 0, 0, 0, 0, 0, 0, 0 };
            let mut word: u64 = 0;
            for (0..8) |i| { word |= @as(u64, bytes[i]) << @as(u64, i * 8); }
            let mut s: i32 = 0;
            for (0..4) |i| { s += take8(i * 2 + 1); s += take8(10 - i); }
            for (0..3) |i| { let k: i8 = 3 * i - 4; s += k; }
            return @intCast(i32, word) + s;
        };
    )") == 1 + (1 + 3 + 5 + 7) + (10 + 9 + 8 + 7) + (-4 - 1 + 2));
    }

    SECTION("A result past the target keeps the counter's type, so it needs a cast there") {
        helpers::expect_compile_error(R"(
        const take8 = fn(x: u8): i32 { return @as(i32, x); };
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (0..200) |i| { s += take8(i * 2); }
            return s;
        };
    )");
    }

    SECTION("A counter of a runtime bound has no range to keep") {
        helpers::expect_compile_error(R"(
        const take8 = fn(x: u8): i32 { return @as(i32, x); };
        pub const main = fn(): i32 {
            let mut n: usize = 4;
            let mut s: i32 = 0;
            for (0..n) |i| { s += take8(i * 2); }
            return s;
        };
    )");
    }
}

TEST_CASE("a range counter sized by a `comptime` bound converts per instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(comptime n: usize): i32 {
            let mut s: i32 = 0;
            for (0..n) |i| { let b: u8 = i; s += @as(i32, b); }
            return s;
        };
        pub const main = fn(): i32 { return f(4) + f(3); };
    )") == 6 + 3);
}

TEST_CASE("a range counter can be matched on, addressed, but not assigned") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (0..3) |i| {
                s += match (i) { 0 => 10, 1 => 20, _ => 30 };
                let p = &i;
                s += @intCast(*p);
            }
            return s;
        };
    )") == 60 + 3);
    helpers::expect_compile_error(
        "pub const main = fn(): i32 { for (0..3) |i| { i = 4; } return 0; };");
}

TEST_CASE("a range whose start is past its end counts down") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (3..0) |i| { s = s * 10 + @as(i32, @intCast(i)); }
            let lo: i32 = 9;
            let hi: i32 = 7;
            for (lo..hi) |i| { s = s * 10 + i; }
            for (hi..=lo) |i| { s = s * 10 + i; }
            return if (s == 32198789) 7 else 1;
        };
    )") == 7);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (-1..=-8) |i| { s += @as(i32, @intCast(i)); }
            return -s;
        };
    )") == 36);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            let k: i32 = 4;
            for (k..k) |_| { n += 1; }
            for (k..=k) |_| { n += 10; }
            return n;
        };
    )") == 10);
}

TEST_CASE("a descending range reaches its type's extremes") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(lo: u8, hi: u8): i32 {
            let mut n: i32 = 0;
            for (lo..=hi) |_| { n += 1; }
            return n;
        };
        pub const main = fn(): i32 {
            let mut m: i32 = 0;
            for (127i8..=-128) |_| { m += 1; }
            return (count(255, 0) - 256) + (m - 256);
        };
    )") == 0);
}

TEST_CASE("a descending range folds at compile time and unrolls") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(a: i32, b: i32): i32 { let mut s: i32 = 0; for (a..=b) |i| { s += i; } return s; };
        const K = @call(.compile_time, sum, 5, 2);
        pub const main = fn(): i32 {
            let mut u: i32 = 0;
            unroll for (4..1) |i| { u = u * 10 + i; }
            return if (K == 14 and u == 432) 9 else 1;
        };
    )") == 9);
}

TEST_CASE("a descending range counter converts when its values fit") {
    CHECK(helpers::compile_and_run(R"(
        const take = fn(x: u8): i32 { return x; };
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (200..=198) |i| { s += take(i); }
            return s - 500;
        };
    )") == 97);
}

TEST_CASE("a subscript range cannot count down") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 { let a: [5]i32 = .{1, 2, 3, 4, 5}; const s = a[3..1]; return 0; };
    )",
                          sema::error::ILLEGAL_OPEN_RANGE));
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let a: [5]i32 = .{1, 2, 3, 4, 5}; let s = a[2..=1]; return @intCast(s.len); };
    )") == 0);
}

TEST_CASE("an inclusive range stops at its type's maximum") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(lo: u8, hi: u8): i32 {
            let mut n: i32 = 0;
            for (lo..=hi) |_| { n += 1; if (n > 50) { return 99; } }
            return n;
        };
        const AT_COMPILE_TIME = count(250, 255);
        pub const main = fn(): i32 { return count(250, 255) * 10 + AT_COMPILE_TIME; };
    )") == (6 * 10) + 6);
}

TEST_CASE("an inclusive range folded at compile time includes its end") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32): i32 { let mut s: i32 = 0; for (0..=n) |i| { s += i; } return s; };
        const K = sum(3);
        pub const main = fn(): i32 { return K; };
    )") == 6);
}

TEST_CASE("a range counter converts at compile time as it does at runtime") {
    // Each body gives the same value from a constant's initializer and from a call that runs
    const auto body{GENERATE(as<std::string_view>{},
                             // Beside a typed integer, in arithmetic, a comparison and a shift
                             "for (0..5) |i| { s += i; }",
                             "for (1..=4) |i| { s = s * i + i * s + 1; }",
                             "let n: i32 = 2; for (0..5) |i| { if (i < n) { s += 1; } }",
                             "let n: i32 = 2; for (0..5) |i| { if (n == i) { s += 1; } }",
                             "let n: i32 = 3; for (0..3) |i| { s |= n << i; }",
                             // Descending, negative, and open beside an array
                             "for (5..1) |i| { s += i; } for (3..=1) |i| { s = s * 2 + i; }",
                             "for (-3..=4) |i| { s += i; }",
                             "for (a, 0..) |x, i| { s += x * i; }",
                             "for (a, 5..) |x, i| { s += x * i; }",
                             "for (a, 0..3) |x, i| { s += x * i; }",
                             // Arithmetic with an untyped constant keeps the range, below zero too
                             "for (0..4) |i| { s += i * 2 + 1; s += 10 - i; }",
                             "for (0..3) |i| { s += i - 1; s += 5 + i - 3; }",
                             "for (0..3) |i| { let k: i8 = 3 * i - 4; s += k + 4; }",
                             "for (1..4) |i| { for (0..3) |j| { s = s * i + j * 2; } }",
                             // Assigned, passed and cast
                             "for (0..5) |i| { let k: u8 = i; s += take(k) + take(i * 50); }",
                             "for (0..5) |i| { s += @as(i32, i); s += @intCast(i); }",
                             "for (4..9) |i| { let u: u8 = @intCast(i); s += u; }")};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const take = fn(x: u8): i32 {{ return x; }};
        const run = fn(): i32 {{
            const a = [_]i32{{ 1, 2, 3 }};
            let mut s: i32 = 0;
            {}
            return s + a[0];
        }};
        const K = run();
        pub const main = fn(): i32 {{ return if (K == run() and K > 1) 7 else 1; }};
    )",
                                               body)) == 7);
}

TEST_CASE("a compile-time range counter that doesn't fit is an error, as at runtime") {
    using enum sema::error;
    const auto [body, code]{GENERATE(table<std::string_view, sema::error>({
        // A type that doesn't hold every value the counter takes
        {"let n: i8 = 1; for (290..300) |i| { if (i == n) { s += 1; } }", NO_PEER_TYPE},
        {"let n: u8 = 1; for (-3..3) |i| { if (i == n) { s += 1; } }", NO_PEER_TYPE},
        // Two counters, and a binding of one, keep their own type
        {"for (0..3) |i| { s += i * i; }", NO_PEER_TYPE},
        {"for (0..3) |i| { let x = i; s += x; }", NO_PEER_TYPE},
        // A bound the program works out gives no range
        {"let mut m: usize = 3; m += 1; for (0..m) |i| { s += i; }", NO_PEER_TYPE},
    }))};
    CAPTURE(body);
    const auto source{[&](std::string_view main) {
        return fmt::format(
            "const run = fn(): i32 {{ let mut s: i32 = 0; {} return s; }};\n{}", body, main);
    }};
    CHECK(helpers::raised(source("pub const main = fn(): i32 { return run(); };"), code));
    CHECK(helpers::raised(source("const K = run(); pub const main = fn(): i32 { return K; };"),
                          code));
}

TEST_CASE("a range counter converts in a `comptime` block and with a `comptime` bound") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(comptime n: usize): i32 {
            let mut s: i32 = 0;
            for (0..n) |i| { s += i; }
            return s;
        };
        const K = sum(4) + sum(3);
        pub const main = fn(): i32 {
            comptime {
                let mut s: i32 = 0;
                for (0..4) |i| { s += i * 2; }
                if (s != 12) { @compileError("the counter's sum is wrong"); }
            }
            return K;
        };
    )") == 6 + 3);
}

TEST_CASE("A cast at one end of a range takes the type of the other") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let n: i64 = 3;
            let mut sum: i32 = 0;
            for (0u8..@intCast(n)) |x| { sum += @as(i32, @intCast(@sizeOf(@TypeOf(x)))); }
            for (@intCast(n)..6u8) |x| { sum += x; }
            return sum;
        };
    )") == 15);
}

TEST_CASE("A cast at one end of a range takes the type of the other where the loop is unrolled") {
    CHECK(helpers::compile_and_run(R"(
        const sizes = fn(comptime n: i64): i32 {
            let mut sum: i32 = 0;
            unroll for (0u8..@intCast(n)) |x| { sum += @as(i32, @intCast(@sizeOf(@TypeOf(x)))); }
            unroll for (@intCast(n)..6u8) |x| { sum += x; }
            return sum;
        };
        const known = fn(n: i64): i32 {
            let mut sum: i32 = 0;
            for (0u8..@intCast(n)) |x| { sum += @as(i32, @intCast(@sizeOf(@TypeOf(x)))); }
            for (@intCast(n)..6u8) |x| { sum += x; }
            return sum;
        };
        pub const main = fn(): i32 { comptime @assert(known(3) == 15); return sizes(3); };
    )") == 15);
}

} // namespace ghoti::tests
