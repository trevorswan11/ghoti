#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/warnings.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::warning_level;

constexpr std::string_view PRELUDE{R"(
const Option = builtin.Option;
const Counter = struct {
    n: i32,
    pub const bump = fn(&mut self): void { self.n += 1; };
};
const write = fn(p: &mut i32): void { p = 1; };
)"};

// `body` as the statements of a function, after the prelude
[[nodiscard]] auto program_of(std::string_view body) -> std::string {
    return std::string{PRELUDE} + "pub const run = fn(): void {\n" + std::string{body} + "\n};\n";
}

// The diagnostics of `body` as the statements of a function
[[nodiscard]] auto analyzed(std::string_view body, warning_level policy = warning_level::WARN)
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, program_of(body));
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.testing = true, .unused_mut_policy = policy}, {});
}

// The names `body` declares `mut` and never writes to, in source order
[[nodiscard]] auto unwritten_in(std::string_view body) -> std::vector<std::string> {
    const auto found{analyzed(body)};
    helpers::check_errors<sema::diagnostic>(found.errors);

    std::vector<std::string> names;
    for (const auto& warning : found.warnings) {
        CHECK(warning.get_error() == sema::error::UNUSED_MUT);
        names.emplace_back(helpers::name_at(program_of(body), warning));
    }
    return names;
}

} // namespace

TEST_CASE("A `let mut` local nothing writes to warns, and offers to remove the `mut`") {
    constexpr std::string_view body{R"(
    let mut kept: i32 = 1;
    let mut changed: i32 = 1;
    changed += kept;
)"};
    const auto                 found{analyzed(body)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& warning{found.warnings[0]};
    CHECK(warning.get_error() == sema::error::UNUSED_MUT);
    CHECK(helpers::name_at(program_of(body), warning) == "kept");

    const auto fixes{warning.get_fixes()};
    REQUIRE(fixes.size() == 1);
    CHECK(fixes.front().title == "Remove `mut`");
    REQUIRE(fixes.front().edits.size() == 1);
    CHECK(fixes.front().edits.front().replacement.empty());
    const auto removed{fixes.front().edits.front().span};
    CHECK(removed.end.column - removed.start.column == std::string_view{"mut "}.size());
}

TEST_CASE(
    "An assignment, a `&mut` or `^mut`, a method call and a writing builtin count as a write") {
    CHECK(unwritten_in(R"(
    let mut assigned: i32 = 1;
    assigned = 2;
    let mut compound: i32 = 1;
    compound <<= 1;
    let mut field = Counter{ .n = 0 };
    field.n = 3;
    let mut referenced: i32 = 1;
    write(&mut referenced);
    let mut pointed: i32 = 1;
    let p = ^mut pointed;
    let mut receiver = Counter{ .n = 0 };
    receiver.bump();
    let mut tuple: struct { i32, Counter } = .{ 1, .{ .n = 0 } };
    tuple.1.bump();
    let mut copied: [2]u8 = undefined;
    @memset(copied, 0);
    _ = assigned + compound + field.n + referenced + receiver.n + tuple.0 + copied[0];
    _ = p;
)")
              .empty());
}

TEST_CASE("A read, a comparison and a pass by value are not writes") {
    CHECK(unwritten_in(R"(
    let mut read: i32 = 1;
    let mut compared: i32 = 1;
    let mut member = Counter{ .n = 0 };
    let copy = read + member.n;
    if (compared == copy) { _ = member; }
)") == std::vector<std::string>{"read", "compared", "member"});
}

TEST_CASE("A match, loop or destructuring that captures by `&mut` may write what it takes apart") {
    CHECK(unwritten_in(R"(
    let mut matched: struct { i32, i32 } = .{ 1, 2 };
    match (matched) {
        .{ |&mut first|, _ } => { first = 5; },
    }
    let mut unwrapped: Option(i32) = .{ .some = 1 };
    if (unwrapped) |&mut v| { v = 2; }
    let mut taken: struct { i32, i32 } = .{ 1, 2 };
    let .{ |&mut left|, _ } = taken;
    left = 9;
    let mut listed: i32 = 1;
    let other: i32 = 2;
    match (.{ listed, other }) {
        .{ |&mut a|, _ } => { a = 3; },
    }
)")
              .empty());
}

TEST_CASE("A `let mut` pattern warns for each name it binds that is never written") {
    constexpr std::string_view body{R"(
    let mut .{ |still|, |moved| } = .{ 1, 2 };
    moved += still;
)"};
    const auto                 found{analyzed(body)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    CHECK(found.warnings[0].get_error() == sema::error::UNUSED_MUT);
    CHECK(helpers::name_at(program_of(body), found.warnings[0]) == "still");
    // The `mut` is the whole pattern's, so there is no edit that fixes one name
    CHECK(found.warnings[0].get_fixes().empty());
}

TEST_CASE("A `|mut x|` capture nothing writes to warns wherever it is written") {
    CHECK(unwritten_in(R"(
    let .{ |mut a|, |b| } = .{ 1, 2 };
    let o: Option(i32) = .{ .some = 1 };
    if (o) |mut c| { _ = c; }
    while (o) |mut d| { _ = d; break; }
    for (0..2) |mut e| { _ = e; }
    let f = match (a + b) {
        3 |mut g| => g,
        _ => 0,
    };
    match (o) {
        .some(|mut h|) => { _ = h; },
        .none => {},
    }
    _ = f;
)") == std::vector<std::string>{"a", "c", "d", "e", "g", "h"});

    CHECK(unwritten_in(R"(
    let .{ |mut a|, |b| } = .{ 1, 2 };
    a += b;
    for (0..2) |mut e| { e += 1; }
)")
              .empty());
}

TEST_CASE("A name starting with `_` and a `NOLINT(unused-mut)` line are left alone") {
    CHECK(unwritten_in(R"(
    let mut _spare: i32 = 1;
    let mut quiet: i32 = 1; // NOLINT(unused-mut)
    // NOLINTNEXTLINE(unused-mut)
    let mut next: i32 = 1;
    let mut every: i32 = 1; // NOLINT
    let mut other: i32 = 1; // NOLINT(unused)
    _ = _spare + quiet + next + every + other;
)") == std::vector<std::string>{"other"});
}

TEST_CASE("-W unused-mut=error makes the warning an error and ignore drops it") {
    constexpr std::string_view body{"    let mut x: i32 = 1;\n    _ = x;"};
    const auto                 denied{analyzed(body, warning_level::DENY)};
    REQUIRE(denied.errors.size() == 1);
    CHECK(denied.errors[0].get_error() == sema::error::UNUSED_MUT);
    CHECK(denied.warnings.empty());

    const auto ignored{analyzed(body, warning_level::ALLOW)};
    CHECK(ignored.errors.empty());
    CHECK(ignored.warnings.empty());
}

TEST_CASE("Warning levels are set by family, with `all` for every warning") {
    sema::warning_levels levels;
    CHECK(levels.of(sema::error::UNUSED_MUT) == warning_level::WARN);

    CHECK(levels.set("all", warning_level::DENY));
    CHECK(levels.set("unused", warning_level::ALLOW));
    CHECK(levels.of(sema::error::UNUSED_DECLARATION) == warning_level::ALLOW);
    CHECK(levels.of(sema::error::UNUSED_MUT) == warning_level::DENY);
    CHECK(levels.of(sema::error::DEPRECATED_USE) == warning_level::DENY);
    CHECK(levels.of(sema::error::ALIASED_MUTABLE_CAPTURE) == warning_level::DENY);

    CHECK_FALSE(levels.set("unusd", warning_level::ALLOW));
    CHECK(sema::parse_warning_level("error") == warning_level::DENY);
    CHECK_FALSE(sema::parse_warning_level("loud"));
    for (const auto& warning : sema::WARNINGS) {
        CHECK(sema::warning_family(warning.code) == warning.family);
    }
}

TEST_CASE("`.await` polls a future where it is, which writes it") {
    CHECK(unwritten_in(R"(
    const one = async fn(): i32 { return 1; };
    const outer = async fn(): i32 {
        let mut f = one();
        return f.await;
    };
    _ = outer;
)")
              .empty());
}

TEST_CASE("A stream a `for (s) |x| .await` takes is written by the loop") {
    CHECK(unwritten_in(R"(
    const items = async gen fn(): i32 { yield 1; };
    const walk = async fn(): void {
        let mut s = items();
        for (s) |x| .await { _ = x; }
    };
    _ = walk;
)")
              .empty());
}

} // namespace ghoti::tests
