#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

// `Count` gives `1..=to`, and `Owns` gives `left` move-only values
constexpr std::string_view ITERATORS{R"(
    const Count = struct {
        at: i32 = 0,
        to: i32,
        pub const next = fn(&mut self): builtin.Option(i32) {
            if (self.at == self.to) return .none;
            self.at += 1;
            return .some(self.at);
        };
    };
    impl builtin.Iterator for Count { const Item = i32; }

    @[move_only] const Owner = struct {
        log: ^mut i32,
        pub const release = fn(self): void { *self.log += 1; };
    };
    const Owns = struct {
        left: i32,
        log: ^mut i32,
        pub const next = fn(&mut self): builtin.Option(Owner) {
            if (self.left == 0) return .none;
            self.left -= 1;
            return .some(.{ .log = self.log });
        };
    };
    impl builtin.Iterator for Owns { const Item = Owner; }
    const evens = gen fn(n: i32): i32 {
        for (0..n) |i| { if (@rem(i, 2) == 0) yield i; }
    };
    const total = fn(it: &mut dyn builtin.Iterator(Item = i32)): i32 {
        let mut sum: i32 = 0;
        for (it) |x| { sum += x; }
        return sum;
    };
    const bounded = fn(it: impl builtin.Iterator(Item = i32)): i32 {
        let mut sum: i32 = 0;
        for (move it) |x| { sum += x; }
        return sum;
    };
)"};

} // namespace

TEST_CASE(
    "a `for` over an iterator takes its items until it has none, at runtime and compile time") {
    struct row {
        std::string_view body;
        u32              expected;
    };
    const auto [body, expected]{GENERATE(
        row{"for (Count{ .to = 4 }) |x| { n += x; }", 10},
        row{"for (Count{ .to = 0 }) |_| { n += 1; }", 0},
        // Borrowed, and still usable after
        row{"let mut it: Count = .{ .to = 9 };"
            "for (&mut it) |x| { if (x == 3) break; n += x; }"
            "for (&mut it) |x| { if (x == 5) continue; if (x == 7) break; n += x; } n += it.at * "
            "10;",
            1 + 2 + 4 + 6 + 70},
        row{"let mut it: Count = .{ .to = 3 }; for (move it) |x| { n += x; }", 6},
        row{"let mut it: Count = .{ .to = 3 }; let r = &mut it; for (r) |x| { n += x; }", 6},
        // Whichever subject ends first, and an iterator gives up nothing the turn doesn't take
        row{"for (Count{ .to = 50 }, 0..3) |x, i| { n += x * @intCast(i32, i); }", 0 + 2 + 6},
        row{"for (Count{ .to = 3 }, 10..) |x, i| { n += x * @intCast(i32, i); }", 10 + 22 + 36},
        row{"for (Count{ .to = 3 }, Count{ .to = 2 }) |a, b| { n += a * b; }", 5},
        row{"let mut it: Count = .{ .to = 9 }; let arr = [_]i32{ 1, 1 };"
            "for (&mut it, arr) |x, a| { n += x + a; } n += it.at * 10;",
            25},
        row{"for (Count{ .to = 3 }) |x| { if (x == 9) break; } else { n = 5; }", 5},
        row{"n = l: for (Count{ .to = 3 }) |x| { if (x == 2) break :l x * 10; } else 0;", 20},
        row{"out: for (Count{ .to = 3 }) |a| { for (Count{ .to = 3 }) |b| {"
            "if (b == 2) continue :out; if (a == 3) break :out; n += 1; } }",
            2},
        row{"for (Count{ .to = 3 }) |mut x| { x += 1; n += x; }", 9},
        row{"for (Count{ .to = 3 }) |&x| { n += *x; }", 6},
        row{"for (Owns{ .left = 3, .log = ^mut n }) |o| { o.release(); }", 3},
        row{"for (Owns{ .left = 3, .log = ^mut n }) |o| { let kept = move o; kept.release(); }", 3},
        row{"for (evens(7)) |x| { n += x; }", 12},
        row{"let mut it: Count = .{ .to = 4 }; n = total(&mut it) + bounded(Count{ .to = 3 });",
            16})};
    CAPTURE(body);
    const std::string_view main{
        GENERATE("pub const main = fn(): i32 { return run(); };",
                 "const R = run(); pub const main = fn(): i32 { return R; };")};
    CAPTURE(main);
    CHECK(helpers::compile_and_run(
              fmt::format("{}\nconst run = fn(): i32 {{ let mut n: i32 = 0; {} return n; }};\n{}",
                          ITERATORS,
                          body,
                          main)) == expected);
}

TEST_CASE("an `unroll for` runs its body once for each item an iterator gives") {
    CHECK(helpers::compile_and_run(std::string{ITERATORS} + R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            unroll for (Count{ .to = 4 }, 0..) |x, i| {
                const twice = x * 2;
                n += twice * @intCast(i32, i);
            }
            return n;
        };
    )") == 40);
}

TEST_CASE("an iterator a `for` can't advance is an error") {
    const auto with{[](std::string_view fn) {
        return fmt::format("{}\npub const f = {}; pub const main = fn(): void {{}};\n"
                           "const Used = @TypeOf(f);",
                           ITERATORS,
                           fn);
    }};
    using enum sema::error;
    CHECK(helpers::raised(
        with("fn(): void { let mut it: Count = .{ .to = 1 }; for (it) |x| { _ = x; } }"),
        COPIED_ITERATOR));
    CHECK(helpers::raised(with("fn(it: &Count): void { for (it) |x| { _ = x; } }"),
                          ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(with("fn(): void { let mut it: Owns = .{ .left = 1, .log = undefined };"
                               "for (move it) |o| { o.release(); } _ = it.next(); }"),
                          READ_OF_UNDEFINED));
    CHECK(helpers::raised(
        with("fn(n: Owns): void { for (move n) |o| { o.release(); o.release(); } }"),
        READ_OF_UNDEFINED));
    CHECK(helpers::raised(with("fn(n: u8): void { for (n) |o| { _ = o; } }"), TYPE_MISMATCH));
}

TEST_CASE("a container's `for` offers its `.iter()`") {
    const auto found{helpers::analysis_diagnostics(std::string{ITERATORS} + R"(
        const Bag = struct { n: i32, pub const iter = fn(&self): Count { return .{ .to = self.n }; }; };
        pub const f = fn(b: Bag): void { for (b) |x| { _ = x; } };
    )")};
    REQUIRE(found.errors.size() == 1);
    const auto fixes{found.errors[0].to_formattable().fixes};
    REQUIRE(fixes.size() == 1);
    CHECK(fixes[0].edits[0].replacement == ".iter()");
}

} // namespace ghoti::tests
