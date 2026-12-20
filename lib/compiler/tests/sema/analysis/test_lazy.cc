#include <algorithm>
#include <atomic>
#include <chrono>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "compiler/gir/module.hh"
#include "compiler/module/memory_loader.hh"
#include "helpers/analysis.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr helpers::analysis_settings LAZY_EXECUTABLE{.entry = true, .check_all = false};
constexpr helpers::analysis_settings LAZY_TESTS{.testing = true, .entry = true, .check_all = false};
constexpr helpers::analysis_settings CHECK_ALL_EXECUTABLE{.entry = true};

[[nodiscard]] auto has_function(const helpers::analyzed_program& run, std::string_view name)
    -> bool {
    return std::ranges::any_of(run.out->gir->get_functions(),
                               [&](const auto& fn) { return fn->get_name() == name; });
}

constexpr std::string_view WIN_MODULE{R"(
    extern("kernel32") const GetLastError: fn(): u32;
    pub const last_error = fn(): u32 { return GetLastError(); };
)"};

[[nodiscard]] auto emit(helpers::sema_test_context& ctx) -> gir::module_t& {
    return helpers::program_gir(ctx);
}

} // namespace

TEST_CASE("A lazy build skips the errors of declarations nothing reaches") {
    const auto source{GENERATE(as<std::string_view>{},
                               R"(
        const unused = fn(): i32 { return true; };
        pub const main = fn(): i32 { return 0; };
    )",
                               R"(
        const unused: i32 = true;
        pub const main = fn(): i32 { return 0; };
    )",
                               R"(
        const S = struct {
            const broken = fn(): i32 { return true; };
        };
        pub const main = fn(): i32 { return 0; };
    )",
                               R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Square = struct { side: i32 };
        impl Shape for Square {
            pub const area = fn(&self): i32 { return true; };
        }
        pub const main = fn(): i32 { return 0; };
    )")};

    const auto lazy{helpers::analyze_source(source, LAZY_EXECUTABLE)};
    CHECK(lazy->out->succeeded());

    const auto eager{helpers::analyze_source(source, CHECK_ALL_EXECUTABLE)};
    CHECK_FALSE(eager->out->succeeded());
}

TEST_CASE("A lazy build reports the errors of what its roots reach") {
    const auto source{GENERATE(as<std::string_view>{},
                               R"(
        const helper = fn(): i32 { return true; };
        const middle = fn(): i32 { return helper(); };
        pub const main = fn(): i32 { return middle(); };
    )",
                               R"(
        const exported = fn(): i32 { return true; };
        @export(exported, .{ .name = "exported" });
        pub const main = fn(): i32 { return 0; };
    )",
                               R"(
        const limit: i32 = true;
        pub const main = fn(): i32 { return limit; };
    )",
                               R"(
        comptime { const bad: i32 = true; }
        pub const main = fn(): i32 { return 0; };
    )")};
    const auto lazy{helpers::analyze_source(source, LAZY_EXECUTABLE)};
    CHECK_FALSE(lazy->out->succeeded());
}

TEST_CASE("A lazy build emits only the functions its roots reach") {
    const auto run{helpers::analyze_source(R"(
        const used = fn(): i32 { return 1; };
        const unused = fn(): i32 { return 2; };
        pub const main = fn(): i32 { return used(); };
    )",
                                           LAZY_EXECUTABLE)};
    REQUIRE(run->out->succeeded());
    CHECK(has_function(*run, "used"));
    CHECK_FALSE(has_function(*run, "unused"));
}

TEST_CASE("A lazy test build roots its tests") {
    const auto passing{helpers::analyze_source(R"(
        const unused = fn(): i32 { return true; };
        const twice = fn(x: i32): i32 { return x * 2; };
        test "twice" { @expect(twice(2) == 4); }
    )",
                                               LAZY_TESTS)};
    CHECK(passing->out->succeeded());
    CHECK(has_function(*passing, "twice"));

    const auto failing{helpers::analyze_source(R"(
        const broken = fn(): i32 { return true; };
        test "broken" { @expect(broken() == 1); }
    )",
                                               LAZY_TESTS)};
    CHECK_FALSE(failing->out->succeeded());
}

TEST_CASE("Unreferenced imported extern contributes no library") {
    auto ctx{helpers::checked_program(
        R"(
            import "win.gh" as win;
            pub const main = fn(args: [][:0]u8): void {};
        )",
        {helpers::mock_file{"win.gh", WIN_MODULE, "win"}})};

    auto& gir_mod{emit(*ctx)};
    CHECK(gir_mod.has_function("GetLastError"));
    CHECK(gir_mod.has_function("last_error"));
    REQUIRE(gir_mod.get_required_libraries().size() == 1);

    const std::vector<std::string_view> roots{"main"};
    gir_mod.prune_unreachable(roots);

    CHECK_FALSE(gir_mod.has_function("GetLastError"));
    CHECK_FALSE(gir_mod.has_function("last_error"));
    CHECK(gir_mod.get_required_libraries().empty());
}

TEST_CASE("Transitively referenced imported extern is retained") {
    auto ctx{helpers::checked_program(
        R"(
            import "win.gh" as win;
            pub const main = fn(args: [][:0]u8): void {
                let e = win.last_error();
            };
        )",
        {helpers::mock_file{"win.gh", WIN_MODULE, "win"}})};

    auto& gir_mod{emit(*ctx)};

    const std::vector<std::string_view> roots{"main"};
    gir_mod.prune_unreachable(roots);

    CHECK(gir_mod.has_function("GetLastError"));
    CHECK(gir_mod.has_function("last_error"));
    REQUIRE(gir_mod.get_required_libraries().size() == 1);
    CHECK(gir_mod.get_required_libraries()[0] == "kernel32");
}

TEST_CASE("An unreferenced root-module extern is pruned too") {
    auto ctx{helpers::checked_program(R"(
        extern("kernel32") const GetLastError: fn(): u32;
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto& gir_mod{emit(*ctx)};

    const std::vector<std::string_view> roots{"main"};
    gir_mod.prune_unreachable(roots);

    CHECK_FALSE(gir_mod.has_function("GetLastError"));
    CHECK(gir_mod.get_required_libraries().empty());
}

TEST_CASE("A referenced root-module extern is retained") {
    auto ctx{helpers::checked_program(R"(
        extern("kernel32") const GetLastError: fn(): u32;
        pub const main = fn(args: [][:0]u8): void {
            let e = GetLastError();
        };
    )")};

    auto& gir_mod{emit(*ctx)};

    const std::vector<std::string_view> roots{"main"};
    gir_mod.prune_unreachable(roots);

    CHECK(gir_mod.has_function("GetLastError"));
    REQUIRE(gir_mod.get_required_libraries().size() == 1);
}

TEST_CASE("A module an earlier analysis checked is analyzed only where something reaches it") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        import "dep.gh" as dep;
        pub const f = fn(): i32 { return dep.used(); };
    )");
    loader.add("dep.gh", R"(
        pub const used = fn(): i32 { return 1; };
        const broken: i32 = true;
    )");

    // Checked in full, the unused `broken` is an error
    const auto fresh{helpers::analyze_files(loader, "main.gh")};
    CHECK_FALSE(fresh->out->succeeded());

    const auto again{helpers::analyze_files(loader, "main.gh", {.checked_before = {"dep.gh"}})};
    CHECK(again->out->succeeded());
}

TEST_CASE("A test build with `test_all` analyzes the tests of every module it checks") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        import "dep.gh" as dep;
        pub const f = fn(): i32 { return dep.used(); };
    )");
    loader.add("dep.gh", R"(
        pub const used = fn(): i32 { return 1; };
        test "t" { const x: i32 = true; }
    )");

    // Only the root's tests, and what they import, run in a plain test build
    const auto root_only{helpers::analyze_files(loader, "main.gh", {.testing = true})};
    CHECK(root_only->out->succeeded());

    const auto every{
        helpers::analyze_files(loader, "main.gh", {.testing = true, .test_all = true})};
    CHECK_FALSE(every->out->succeeded());
}

TEST_CASE("A cancel flag set during a long compile-time evaluation stops it") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const spin = fn(): u64 {
            @setEvalUnrollLimit(4000000001);
            let mut i: u64 = 0;
            while (i < 4000000000) { i += 1; }
            return i;
        };
        pub const spun = spin();
    )");
    std::atomic<bool> cancel{false};
    std::jthread      editor{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        cancel.store(true);
    }};
    const auto        run{helpers::analyze_files(loader, "main.gh", {.cancel = cancel})};
    CHECK(run->out->cancelled);
    CHECK(run->out->diagnostics.empty());
}

TEST_CASE(
    "A cancel flag set while a compile-time generator runs ends it and the frames it parked") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const parked = gen fn(): u64 { yield 1; yield 2; };
        const slow = gen fn(): u64 {
            @setEvalUnrollLimit(4000000001);
            let mut i: u64 = 0;
            while (i < 4000000000) {
                i += 1;
                if (i % 1000000 == 0) { yield i; }
            }
        };
        const spin = fn(): u64 {
            @setEvalUnrollLimit(4000000001);
            let mut p = parked();
            _ = p.next();
            let mut g = slow();
            let mut total: u64 = 0;
            while (g.next()) |v| { total +%= v; }
            return total;
        };
        pub const spun = spin();
    )");
    std::atomic<bool> cancel{false};
    std::jthread      editor{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        cancel.store(true);
    }};
    const auto        run{helpers::analyze_files(loader, "main.gh", {.cancel = cancel})};
    CHECK(run->out->cancelled);
    CHECK(run->out->diagnostics.empty());
}

TEST_CASE("A set cancel flag stops the analysis") {
    mod::memory_loader loader;
    loader.add("main.gh", "pub const f = fn(): i32 { return 1; };");
    const std::atomic<bool> cancel{true};
    const auto              run{helpers::analyze_files(loader, "main.gh", {.cancel = cancel})};
    CHECK(run->out->cancelled);
    CHECK(run->out->diagnostics.empty());
    CHECK_FALSE(run->out->succeeded());
}

} // namespace ghoti::tests
