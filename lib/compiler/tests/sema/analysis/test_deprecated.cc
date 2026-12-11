#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/utility.hh>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using helpers::mock_file;

// `source`'s diagnostics from a test build that treats deprecated uses by `policy`
[[nodiscard]] auto analyzed(std::string_view              source,
                            sema::deprecation_policy      policy,
                            const std::vector<mock_file>& imports = {})
    -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    std::vector<std::pair<std::string, std::filesystem::path>> libraries;
    for (const auto& mock : imports) {
        loader.add(mock.path, std::string{mock.source});
        if (mock.name) { libraries.emplace_back(std::string{*mock.name}, mock.path); }
    }
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.testing = true, .deprecated_policy = policy}, libraries);
}

// The warning messages analyzing `source` reported, after checking it raised no errors
[[nodiscard]] auto warnings_of(std::string_view         source,
                               sema::deprecation_policy policy = sema::deprecation_policy::WARN,
                               const std::vector<mock_file>& imports = {})
    -> std::vector<std::string> {
    const auto found{analyzed(source, policy, imports)};
    helpers::check_errors<sema::diagnostic>(found.errors);

    std::vector<std::string> messages;
    for (const auto& warning : found.warnings) {
        CHECK(warning.get_error() == sema::error::DEPRECATED_USE);
        CHECK(warning.to_formattable().level == diagnostic_level::WARNING);
        messages.emplace_back(warning.get_message().value_or(""));
    }
    return messages;
}

using sema::error;

// The deprecation warnings a program reports in sorted order, after checking it has no errors
[[nodiscard]] auto sorted_warnings(std::string_view         source,
                                   sema::deprecation_policy policy = sema::deprecation_policy::WARN)
    -> std::vector<std::string> {
    const helpers::analysis_run run{source, {.deprecated_policy = policy}};
    REQUIRE(run.out().succeeded());
    for (const auto& w : run.out().warnings) {
        CHECK(w.get_error() == error::DEPRECATED_USE);
        CHECK(w.to_formattable().level == diagnostic_level::WARNING);
    }
    auto found{run.warnings()};
    std::ranges::sort(found);
    return found;
}

} // namespace

TEST_CASE("Using a @[deprecated] declaration warns once per use site") {
    const auto warnings{warnings_of(R"(
        @[deprecated("use `newer`")]
        const older = fn(x: i32): i32 { return x; };
        pub const main = fn(): i32 { return older(1) + older(2); };
    )")};
    helpers::check_errors_against<std::string>(
        warnings, "'older' is deprecated: use `newer`", "'older' is deprecated: use `newer`");
}

TEST_CASE("NOLINT(deprecated) leaves out a deprecated use, even under --deprecated=error") {
    constexpr std::string_view source{R"(
        @[deprecated("use `newer`")]
        const older = fn(x: i32): i32 { return x; };
        pub const main = fn(): i32 {
            const kept = older(1); // NOLINT(deprecated)
            // NOLINTNEXTLINE
            const also = older(2);
            return kept + also + older(3);
        };
    )"};
    helpers::check_errors_against<std::string>(warnings_of(source),
                                               "'older' is deprecated: use `newer`");
    CHECK(analyzed(source, sema::deprecation_policy::DENY).errors.size() == 1);
}

TEST_CASE("A deprecated item may use deprecated names without warning") {
    CHECK(warnings_of(R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        @[deprecated] const wrapper = fn(): i32 { return older(); };
        @[deprecated] const generic = fn(comptime T: type, x: T): i32 { return older(); };
        @[deprecated] const Legacy = struct {
            pub const make = fn(): i32 { return older(); };
        };
    )")
              .empty());
}

TEST_CASE("A deprecated generic's monomorphs stay quiet; only the call site warns") {
    const auto warnings{warnings_of(R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        @[deprecated] const generic = fn(comptime T: type, x: T): i32 { return older(); };
        pub const main = fn(): i32 { return generic(i32, 1) + generic(u8, 2); };
    )")};
    helpers::check_errors_against<std::string>(
        warnings, "'generic' is deprecated", "'generic' is deprecated");
}

TEST_CASE("Deprecated fields, types and statics warn where they are named") {
    const auto warnings{warnings_of(R"(
        @[deprecated] const Old = struct { a: i32 };
        const P = struct {
            @[deprecated("use y")] x: i32,
            y: i32,
            @[deprecated] pub const ORIGIN: i32 = 0;
        };
        pub const main = fn(): i32 {
            let o: Old = .{ .a = 1 };
            let p: P = .{ .x = 1, .y = 2 };
            return p.x + P.ORIGIN + o.a;
        };
    )")};
    helpers::check_errors_against<std::string>(warnings,
                                               "'Old' is deprecated",
                                               "'x' is deprecated: use y",
                                               "'x' is deprecated: use y",
                                               "'ORIGIN' is deprecated");
}

TEST_CASE("Initializing a deprecated field warns at the initializer") {
    const auto warnings{warnings_of(R"(
        const P = struct { @[deprecated("use y")] x: i32 = 0, y: i32 };
        const U = union(enum) { @[deprecated] legacy: i32, current: i32 };
        pub const main = fn(): i32 {
            let a: P = .{ .x = 1, .y = 2 };
            let b = P{ .x = 3, .y = 4 };
            let c: P = .{ .y = 5 };
            let u: U = .{ .legacy = 6 };
            return a.y + b.y + c.y;
        };
    )")};
    helpers::check_errors_against<std::string>(
        warnings, "'x' is deprecated: use y", "'x' is deprecated: use y", "'legacy' is deprecated");
}

TEST_CASE("Deprecated uses inside instantiations warn once per site") {
    const auto warnings{warnings_of(R"(
        @[deprecated("use `fresh`")] const stale = fn(): i32 { return 1; };
        const Boxed = fn(comptime T: type): type {
            return struct { @[deprecated("use value")] old: T = 0, value: T };
        };
        const generic = fn(comptime T: type, x: T): i32 { return stale(); };
        const build = fn(comptime T: type): Boxed(T) { return .{ .old = 1, .value = 2 }; };
        pub const main = fn(): i32 {
            let a = build(i32);
            let b = build(i64);
            return generic(i32, 1) + generic(u8, 2) + a.value + @intCast(i32, b.value);
        };
    )")};
    helpers::check_errors_against<std::string>(
        warnings, "'old' is deprecated: use value", "'stale' is deprecated: use `fresh`");
}

TEST_CASE("A deprecated declaration in another module warns at the importing site") {
    const auto warnings{warnings_of(
        R"(
            import "lib.gh" as lib;
            pub const main = fn(): i32 { return lib.old(); };
        )",
        sema::deprecation_policy::WARN,
        helpers::make_vector<mock_file>(mock_file{
            .path   = "lib.gh",
            .source = R"(@[deprecated("gone soon")] pub const old = fn(): i32 { return 0; };)",
        }))};
    helpers::check_errors_against<std::string>(warnings, "'old' is deprecated: gone soon");
}

TEST_CASE("A deprecation message must be a string literal") {
    CHECK(helpers::raised("@[deprecated(1)] const older = fn(): i32 { return 1; };",
                          sema::error::ILLEGAL_ATTRIBUTE));
    CHECK(helpers::raised(R"(@[deprecated("fine")] const older = fn(): i32 { return 1; };)",
                          sema::error::ILLEGAL_ATTRIBUTE) == false);
}

TEST_CASE("--deprecated=ignore and --deprecated=error change what a use reports") {
    constexpr std::string_view source{R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        pub const main = fn(): i32 { return older(); };
    )"};
    CHECK(warnings_of(source, sema::deprecation_policy::ALLOW).empty());

    const auto denied{analyzed(source, sema::deprecation_policy::DENY)};
    CHECK(std::ranges::any_of(
        denied.errors, [](const auto& d) { return d.get_error() == sema::error::DEPRECATED_USE; }));
    CHECK(denied.warnings.empty());
}

TEST_CASE("A deprecated declaration warns once at each site that names it") {
    CHECK(sorted_warnings(R"(
        @[deprecated("use `newer`")]
        const older = fn(x: i32): i32 { return x; };
        pub const main = fn(): i32 { return older(1) + older(2); };
    )") == std::vector<std::string>{"'older' is deprecated: use `newer`",
                                    "'older' is deprecated: use `newer`"});
}

TEST_CASE("Deprecated code names deprecated declarations quietly") {
    CHECK(sorted_warnings(R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        @[deprecated] const wrapper = fn(): i32 { return older(); };
        @[deprecated] const generic = fn(comptime T: type, x: T): i32 { return older(); };
        @[deprecated] const Legacy = struct {
            pub const make = fn(): i32 { return older(); };
        };
        pub const main = fn(): i32 { return 0; };
    )")
              .empty());

    // A deprecated generic's instances stay quiet, and only its call sites warn
    CHECK(sorted_warnings(R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        @[deprecated] const generic = fn(comptime T: type, x: T): i32 { return older(); };
        pub const main = fn(): i32 { return generic(i32, 1) + generic(u8, 2); };
    )") == std::vector<std::string>{"'generic' is deprecated", "'generic' is deprecated"});
}

TEST_CASE("Deprecated fields, types and members warn where they are named") {
    CHECK(sorted_warnings(R"(
        @[deprecated] const Old = struct { a: i32 };
        const P = struct {
            @[deprecated("use y")] x: i32,
            y: i32,
            @[deprecated] pub const ORIGIN: i32 = 0;
        };
        const U = union(enum) { @[deprecated] legacy: i32, current: i32 };
        pub const main = fn(): i32 {
            let o: Old = .{ .a = 1 };
            let p: P = .{ .x = 1, .y = 2 };
            let u: U = .{ .legacy = 6 };
            return p.x + P.ORIGIN + o.a;
        };
    )") == std::vector<std::string>{"'ORIGIN' is deprecated",
                                    "'Old' is deprecated",
                                    "'legacy' is deprecated",
                                    "'x' is deprecated: use y",
                                    "'x' is deprecated: use y"});
}

TEST_CASE("A deprecated declaration in another module warns where it is imported") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        import "lib.gh" as lib;
        pub const main = fn(): i32 { return lib.old(); };
    )");
    loader.add("lib.gh", R"(@[deprecated("gone soon")] pub const old = fn(): i32 { return 0; };)");
    const auto run{helpers::analyze_files(loader, "main.gh", {})};
    REQUIRE(run->out->succeeded());
    REQUIRE(run->out->warnings.size() == 1);
    CHECK((*run->out->warnings.begin()).get_message() == "'old' is deprecated: gone soon");
}

TEST_CASE("The deprecation policy silences a deprecated use or makes it an error") {
    constexpr std::string_view SOURCE{R"(
        @[deprecated] const older = fn(): i32 { return 1; };
        pub const main = fn(): i32 { return older(); };
    )"};
    CHECK(sorted_warnings(SOURCE, sema::deprecation_policy::ALLOW).empty());

    const helpers::analysis_run denied{SOURCE,
                                       {.deprecated_policy = sema::deprecation_policy::DENY}};
    CHECK(denied.codes() == std::vector{error::DEPRECATED_USE});
    CHECK(denied.out().warnings.empty());
}

} // namespace ghoti::tests
