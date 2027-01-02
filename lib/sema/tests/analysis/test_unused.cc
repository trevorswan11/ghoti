#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "sema/warnings.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using sema::warning_level;

// `source`'s diagnostics with libraries `lib`, `extra` and a stand-in std to import
[[nodiscard]] auto analyzed(std::string_view source, warning_level policy)
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    loader.add("lib.gh", "pub const one = 1; pub const @\"a b\" = 2;");
    loader.add("extra.gh", "pub const two = 2;");
    loader.add("std.gh", "pub const three = 3;");
    const std::vector<std::pair<std::string, std::filesystem::path>> libraries{
        {"lib", "lib.gh"}, {"extra", "extra.gh"}, {"std", "std.gh"}};
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.testing = true, .unused_policy = policy}, libraries);
}

// The sorted names `source` warns are unused, after checking it has no errors
[[nodiscard]] auto unused_of(std::string_view source) -> std::vector<std::string> {
    const auto found{analyzed(source, warning_level::WARN)};
    helpers::check_errors<sema::diagnostic>(found.errors);

    std::vector<std::string> names;
    for (const auto& warning : found.warnings) {
        CHECK(warning.get_error() == sema::error::UNUSED_DECLARATION);
        CHECK(warning.to_formattable().level == diagnostic_level::WARNING);
        names.emplace_back(helpers::name_at(source, warning));
    }
    std::ranges::sort(names);
    return names;
}

} // namespace

TEST_CASE("Unused locals, parameters, private declarations and imports warn") {
    CHECK(unused_of(R"(
import lib;
const helper = 4;
pub const shown = 5;

const add = fn(a: i32, b: i32, _c: i32): i32 {
    const unused = 1;
    let _ignored = 2;
    return a;
};

test "uses add" {
    const left = 3;
    _ = add(1, 2, 3);
}
)") == std::vector<std::string>{
           "b",
           "helper",
           "left",
           "lib",
           "unused",
       });
}

TEST_CASE("A local's scope is the innermost body around it, with siblings and nested bodies") {
    CHECK(unused_of(R"(
pub const run = fn(): i32 {
    const outer = 1;
    const first = fn(): i32 {
        const inner = 2;
        return 0;
    };
    const second = fn(): i32 {
        const kept = 3;
        return kept + outer;
    };
    const after = 4;
    return first() + second();
};

pub const sibling = fn(): i32 {
    const inner = 5;
    return inner;
};
)") == std::vector<std::string>{
           "after",
           "inner",
       });
}

TEST_CASE("A name used anywhere in its scope, a member or a later use, is not unused") {
    CHECK(unused_of(R"(
import lib;
const Point = struct {
    x: i32,
    pub const len = fn(self: Point): i32 { return self.x; };
};
const limit = 3;

pub const run = fn(p: Point): i32 {
    const scale = limit;
    const nested = struct { pub const inner = 1; };
    return Point.len(p) * scale + nested.inner + lib.one;
};
)")
              .empty());
}

TEST_CASE("A local kept for what its drop does is not unused") {
    CHECK(unused_of(R"(
const Guard = struct { n: i32 };
impl builtin.Drop for Guard { pub const drop = fn(&mut self): void { self.n = 0; }; }
const Holder = struct { g: Guard, n: i32 };
const Plain = struct { n: i32 };
const lock = fn(): Guard { return .{ .n = 1 }; };
const made = fn(comptime T: type, value: T): void {
    let held = move value;
};

pub const run = fn(on: bool): void {
    let guard = lock();
    let mut typed: Guard = .{ .n = 2 };
    let holder: Holder = .{ .g = lock(), .n = 1 };
    let maybe: builtin.Option(Guard) = .some(lock());
    let plain: Plain = .{ .n = 1 };
    let none: builtin.Option(Plain) = .none;
    if (on) {
        let inner = lock();
        return;
    }
    made(Guard, lock());
};
)") == std::vector<std::string>{
           "none",
           "plain",
       });
}

TEST_CASE("A use spelled as a raw name counts for the name it spells") {
    CHECK(unused_of(R"(
const plain = fn(): i32 { return 1; };
const @"a b" = fn(): i32 { return 2; };
const @"caf\u{e9}" = 3;

pub const run = fn(): i32 {
    const local = 4;
    return @"plain"() + @"a b"() + @"caf\u{e9}" + @"local";
};
)")
              .empty());
}

TEST_CASE("A parameter named only in a later parameter's type or the return type is used") {
    CHECK(unused_of(R"(
pub const pick = fn(comptime T: type, x: T): T { return x; };
pub const width = fn(comptime T: type): type { return T; };
)")
              .empty());
}

TEST_CASE("A naked function's parameters are read by its assembly, so none is unused") {
    CHECK(unused_of(R"(
@[naked] pub const first = fn(a: usize, b: usize) callconv(.c): usize {
    asm { template: "ret", options: (volatile, noreturn) };
};
pub const second = @[naked] fn(a: usize) callconv(.c): usize {
    asm { template: "ret", options: (volatile, noreturn) };
};
pub const plain = fn(c: usize) callconv(.c): usize { return 0; };
)") == std::vector<std::string>{"c"});
}

TEST_CASE("A member access doesn't count as a use of a same-named local") {
    CHECK(unused_of(R"(
const S = struct { len: usize };

pub const run = fn(s: S): usize {
    const len = 4;
    return s.len;
};
)") == std::vector<std::string>{
           "len",
       });
}

TEST_CASE("Each unused warning offers to remove the name or prefix it with '_'") {
    constexpr std::string_view source{R"(
pub const run = fn(a: i32): void {
    const x = 1;
};
)"};
    const auto                 found{analyzed(source, warning_level::WARN)};
    REQUIRE(found.warnings.size() == 2);
    for (const auto& warning : found.warnings) {
        const auto fixes{warning.get_fixes()};
        const bool parameter{helpers::name_at(source, warning) == "a"};
        REQUIRE(fixes.size() == (parameter ? 1 : 2));
        CHECK(fixes.back().title.starts_with("Rename it '_"));
        if (!parameter) {
            CHECK(fixes.front().title == "Remove 'x'");
            CHECK(fixes.front().edits.front().replacement.empty());
        }
    }
}

TEST_CASE("An unused import offers to discard it with 'as _'") {
    const auto found{analyzed(R"(
import lib;
import extra as named;
)",
                              warning_level::WARN)};
    REQUIRE(found.warnings.size() == 2);
    std::vector<std::string> replacements;
    for (const auto& warning : found.warnings) {
        const auto fixes{warning.get_fixes()};
        REQUIRE(fixes.size() == 2);
        CHECK(fixes.back().title == "Discard it with 'as _'");
        replacements.emplace_back(fixes.back().edits.front().replacement);
    }
    std::ranges::sort(replacements);
    CHECK(replacements == std::vector<std::string>{"_", "lib as _"});
}

TEST_CASE("An import in a body or among a type's members warns when nothing names it") {
    CHECK(unused_of(R"(
pub const Held = struct {
    pub a: i32,
    import lib;
    import extra as named;
    pub import extra as shown;
    pub const go = fn(&self): i32 { return self.a + named.two; };
};

pub const run = fn(): i32 {
    import extra as local;
    { import lib as inner; _ = inner.one; }
    return 0;
};
)") == std::vector<std::string>{"lib", "local"});

    // A type's own import is used through the type as well, in the file that declares it
    CHECK(unused_of(R"(
pub const Held = struct { import lib; import extra; };
pub const n = Held.lib.one;
)") == std::vector<std::string>{"extra"});
}

TEST_CASE("An import a test runs the tests of is only told to drop its name") {
    CHECK(unused_of("test { import lib; { import extra; } }").empty());

    const auto* written{GENERATE("test { import lib as named; }",
                                 "test { const S = struct { import lib as named; }; _ = S; }")};
    const auto  found{analyzed(written, warning_level::WARN)};
    REQUIRE(found.warnings.size() == 1);
    const auto fixes{found.warnings.begin()->get_fixes()};
    REQUIRE(fixes.size() == 1);
    CHECK(fixes.front().title == "Discard it with 'as _'");
}

TEST_CASE("Importing std, main and test_runner are never unused") {
    CHECK(unused_of(R"(
import std;
import lib as _;
const main = fn(): i32 { return 0; };
const test_runner = fn(): i32 { return 0; };
)")
              .empty());
}

TEST_CASE("-W unused=error makes unused names errors and ignore drops them") {
    constexpr std::string_view source{R"(
pub const run = fn(): void {
    const x = 1;
};
)"};
    const auto                 denied{analyzed(source, warning_level::DENY)};
    REQUIRE(denied.errors.size() == 1);
    CHECK(denied.errors[0].get_error() == sema::error::UNUSED_DECLARATION);
    CHECK(denied.warnings.empty());

    const auto ignored{analyzed(source, warning_level::ALLOW)};
    CHECK(ignored.errors.empty());
    CHECK(ignored.warnings.empty());
}

TEST_CASE("A library that hides the folder beside a file warns where it is imported") {
    constexpr std::string_view source{"import geo;\nimport lib;\npub const x = geo.a + lib.a;\n"};
    mod::memory_loader         loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    loader.add("geo/mod.gh", "pub const a = 1;");
    loader.add("far/geo.gh", "pub const a = 2;");
    loader.add("lib.gh", "pub const a = 3;");
    const std::vector<std::pair<std::string, std::filesystem::path>> libraries{
        {"geo", "far/geo.gh"}, {"lib", "lib.gh"}};
    const auto found{
        helpers::diagnostics_of(loader,
                                helpers::TEST_FILENAME,
                                {.testing = true, .unused_policy = warning_level::WARN},
                                libraries)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    CHECK(found.warnings[0].get_error() == sema::error::HIDDEN_MODULE);
    CHECK(UNWRAP(found.warnings[0].get_span()).start == source_location{0, 0});
}

TEST_CASE("A pattern's unused name is dropped from the pattern, not renamed") {
    const auto [source, wanted]{GENERATE(table<std::string_view, std::string_view>({
        {"import lib; const .{ .|one| } = lib;", "import lib; const .{ .one = _ } = lib;"},
        {"import lib; const .{ .one = |uno| } = lib;", "import lib; const .{ .one = _ } = lib;"},
        {"import lib as .{ .|one| };", "import lib as .{ .one = _ };"},
        {"import lib as .{ .|@\"a b\"| };", "import lib as .{ .@\"a b\" = _ };"},
        {"const .{ |first|, |kept| } = .{ 1, 2 }; pub const seen = kept;",
         "const .{ _, |kept| } = .{ 1, 2 }; pub const seen = kept;"},
        {"pub const f = fn(p: struct { x: i32 }): void { let .{ .x = |gx| } = p; };",
         "pub const f = fn(p: struct { x: i32 }): void { let .{ .x = _ } = p; };"},
    }))};
    CAPTURE(source);
    const auto found{analyzed(source, warning_level::WARN)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto fixes{found.warnings[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    const auto fixed{helpers::edited(source, fixes.front().edits)};
    CHECK(fixed == wanted);
    const auto again{analyzed(fixed, warning_level::WARN)};
    helpers::check_errors<sema::diagnostic>(again.errors);
    CHECK(again.warnings.empty());
}

} // namespace ghoti::tests
