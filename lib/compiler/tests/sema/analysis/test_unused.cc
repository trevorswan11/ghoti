#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::deprecation_policy;

// `source`'s diagnostics with libraries `lib`, `extra` and a stand-in std to import
[[nodiscard]] auto analyzed(std::string_view source, deprecation_policy policy)
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    loader.add("lib.gh", "pub const one = 1;");
    loader.add("extra.gh", "pub const two = 2;");
    loader.add("std.gh", "pub const three = 3;");
    const std::vector<std::pair<std::string, std::filesystem::path>> libraries{
        {"lib", "lib.gh"}, {"extra", "extra.gh"}, {"std", "std.gh"}};
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.testing = true, .unused_policy = policy}, libraries);
}

// The sorted unused-name warnings of `source`, after checking it has no errors
[[nodiscard]] auto unused_of(std::string_view source) -> std::vector<std::string> {
    const auto found{analyzed(source, deprecation_policy::WARN)};
    helpers::check_errors<sema::diagnostic>(found.errors);

    std::vector<std::string> messages;
    for (const auto& warning : found.warnings) {
        CHECK(warning.get_error() == sema::error::UNUSED_DECLARATION);
        CHECK(warning.to_formattable().level == diagnostic_level::WARNING);
        messages.emplace_back(warning.get_message().value_or(""));
    }
    std::ranges::sort(messages);
    return messages;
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
           "Declaration 'helper' is never used",
           "Import 'lib' is never used",
           "Local 'left' is never used",
           "Local 'unused' is never used",
           "Parameter 'b' is never used",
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
           "Local 'after' is never used",
           "Local 'inner' is never used",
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

TEST_CASE("A member access doesn't count as a use of a same-named local") {
    CHECK(unused_of(R"(
const S = struct { len: usize };

pub const run = fn(s: S): usize {
    const len = 4;
    return s.len;
};
)") == std::vector<std::string>{"Local 'len' is never used"});
}

TEST_CASE("Each unused warning offers to remove the name or prefix it with '_'") {
    const auto found{analyzed(R"(
pub const run = fn(a: i32): void {
    const x = 1;
};
)",
                              deprecation_policy::WARN)};
    REQUIRE(found.warnings.size() == 2);
    for (const auto& warning : found.warnings) {
        const auto fixes{warning.get_fixes()};
        const bool parameter{warning.get_message().value_or("").starts_with("Parameter")};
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
                              deprecation_policy::WARN)};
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

TEST_CASE("Importing std, main and test_runner are never unused") {
    CHECK(unused_of(R"(
import std;
import lib as _;
const main = fn(): i32 { return 0; };
const test_runner = fn(): i32 { return 0; };
)")
              .empty());
}

TEST_CASE("--unused=error makes unused names errors and ignore drops them") {
    constexpr std::string_view source{R"(
pub const run = fn(): void {
    const x = 1;
};
)"};
    const auto                 denied{analyzed(source, deprecation_policy::DENY)};
    REQUIRE(denied.errors.size() == 1);
    CHECK(denied.errors[0].get_error() == sema::error::UNUSED_DECLARATION);
    CHECK(denied.warnings.empty());

    const auto ignored{analyzed(source, deprecation_policy::ALLOW)};
    CHECK(ignored.errors.empty());
    CHECK(ignored.warnings.empty());
}

} // namespace ghoti::tests
