#include <algorithm>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/gir/module.hh"
#include "helpers/analysis.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr helpers::pipeline_settings LAZY_EXECUTABLE{.entry = true, .check_all = false};
constexpr helpers::pipeline_settings LAZY_TESTS{.testing = true, .entry = true, .check_all = false};
constexpr helpers::pipeline_settings CHECK_ALL_EXECUTABLE{.entry = true};

[[nodiscard]] auto has_function(const helpers::uir_sema_run& run, std::string_view name) -> bool {
    return std::ranges::any_of(run.out->gir->get_functions(),
                               [&](const auto& fn) { return fn->get_name() == name; });
}

} // namespace

TEST_CASE("A lazy build skips the errors of declarations nothing reaches", "[uir]") {
    const auto source{GENERATE(std::string_view{R"(
        const unused = fn(): i32 { return true; };
        pub const main = fn(): i32 { return 0; };
    )"},
                               std::string_view{R"(
        const unused: i32 = true;
        pub const main = fn(): i32 { return 0; };
    )"},
                               std::string_view{R"(
        const S = struct {
            const broken = fn(): i32 { return true; };
        };
        pub const main = fn(): i32 { return 0; };
    )"},
                               std::string_view{R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Square = struct { side: i32 };
        impl Shape for Square {
            pub const area = fn(&self): i32 { return true; };
        }
        pub const main = fn(): i32 { return 0; };
    )"})};
    INFO(source);

    const auto lazy{helpers::run_uir_sema(source, LAZY_EXECUTABLE)};
    REQUIRE_FALSE(lazy->out->stopped_at);
    CHECK(lazy->out->succeeded());

    const auto eager{helpers::run_uir_sema(source, CHECK_ALL_EXECUTABLE)};
    REQUIRE_FALSE(eager->out->stopped_at);
    CHECK_FALSE(eager->out->succeeded());
}

TEST_CASE("A lazy build reports the errors of what its roots reach", "[uir]") {
    const auto source{GENERATE(std::string_view{R"(
        const helper = fn(): i32 { return true; };
        const middle = fn(): i32 { return helper(); };
        pub const main = fn(): i32 { return middle(); };
    )"},
                               std::string_view{R"(
        const exported = fn(): i32 { return true; };
        @export(exported, .{ .name = "exported" });
        pub const main = fn(): i32 { return 0; };
    )"},
                               std::string_view{R"(
        const limit: i32 = true;
        pub const main = fn(): i32 { return limit; };
    )"},
                               std::string_view{R"(
        comptime { const bad: i32 = true; }
        pub const main = fn(): i32 { return 0; };
    )"})};
    INFO(source);
    const auto lazy{helpers::run_uir_sema(source, LAZY_EXECUTABLE)};
    REQUIRE_FALSE(lazy->out->stopped_at);
    CHECK_FALSE(lazy->out->succeeded());
}

TEST_CASE("A lazy build emits only the functions its roots reach", "[uir]") {
    const auto run{helpers::run_uir_sema(R"(
        const used = fn(): i32 { return 1; };
        const unused = fn(): i32 { return 2; };
        pub const main = fn(): i32 { return used(); };
    )",
                                         LAZY_EXECUTABLE)};
    REQUIRE(run->out->succeeded());
    CHECK(has_function(*run, "used"));
    CHECK_FALSE(has_function(*run, "unused"));
}

TEST_CASE("A lazy test build roots its tests", "[uir]") {
    const auto passing{helpers::run_uir_sema(R"(
        const unused = fn(): i32 { return true; };
        const twice = fn(x: i32): i32 { return x * 2; };
        test "twice" { @expect(twice(2) == 4); }
    )",
                                             LAZY_TESTS)};
    REQUIRE_FALSE(passing->out->stopped_at);
    CHECK(passing->out->succeeded());
    CHECK(has_function(*passing, "twice"));

    const auto failing{helpers::run_uir_sema(R"(
        const broken = fn(): i32 { return true; };
        test "broken" { @expect(broken() == 1); }
    )",
                                             LAZY_TESTS)};
    REQUIRE_FALSE(failing->out->stopped_at);
    CHECK_FALSE(failing->out->succeeded());
}

namespace {

constexpr std::string_view WIN_MODULE{R"(
    extern("kernel32") const GetLastError: fn(): u32;
    pub const last_error = fn(): u32 { return GetLastError(); };
)"};

[[nodiscard]] auto emit(helpers::sema_test_context& ctx) -> gir::module_t& {
    return helpers::program_gir(ctx);
}

} // namespace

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

} // namespace ghoti::tests
