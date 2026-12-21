#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/codegen/backend_hooks.hh"
#include "compiler/module/file_loader.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/std_names.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

// What follows both names in the check that they are one declaration, and what holds them
struct probe {
    std::string_view name;
    std::string_view suffix;
    std::string_view wrap{"{}"};
};

constexpr std::array PROBES{
    probe{"Option", "(i32)"},
    probe{"Result", "(i32, bool)"},
    probe{"Flow", "(i32, bool)"},
    probe{"cpu", ".model.len"},
    probe{"has_marker", R"((@typeInfo(struct { x: i32 }).@"struct".fields[0], i32))"},
    probe{"require_tagged", R"((std.Option(i32), "x"))"},
    probe{"tag_index", R"((std.Option(i32), "none"))"},
    probe{"callable", "(fn(): i32)"},
    probe{"anonymous_with", "(i32, std.cmp.Equatable)"},
    probe{"return_type", "(fn(): i32)"},
    probe{"Poll", "(i32)"},
    probe{"Generator", "(u8, i32)"},
    probe{"AsyncFrame", "(u8, i32)"},
    probe{"AsyncGenerator", "(u8, i32)"},
    probe{"Item", "(Items)"},
    probe{"Next", "(Items)"},
    probe{"CancelStream", "(Items)"},
    probe{"next", "", "@TypeOf({})"},
    probe{"cancel_stream", "", "@TypeOf({})"},
    probe{"mem_replace", "", "@TypeOf({})"},
    probe{"mem_swap", "", "@TypeOf({})"},
    probe{"mem_read", "", "@TypeOf({})"},
};

// Declarations the probes use, written before `main`
constexpr std::string_view PROBE_DECLARATIONS{R"(
const items = async gen fn(): i32 { yield 1; };
const Items = @TypeOf(items());
)"};

[[nodiscard]] auto probe_of(std::string_view name) -> probe {
    const auto found{std::ranges::find(PROBES, name, &probe::name)};
    return found == PROBES.end() ? probe{.name = name, .suffix = {}} : *found;
}

// Functions a program overrides by declaring its own, which nothing calls by name
constexpr std::array HOOKS{std::string_view{"test_runner"},
                           std::string_view{"panic_handler"},
                           std::string_view{"assert_handler"},
                           std::string_view{"expect_handler"},
                           std::string_view{"require_handler"},
                           std::string_view{"skip_handler"}};

} // namespace

TEST_CASE("The builtin module's file, opened as a module of its own, analyzes cleanly") {
    mod::memory_loader loader;
    loader.add("compiler/builtin.gh",
               std::string{sema::builtin_module_source({}, codegen::llvm_backend_hooks())});
    const auto found{helpers::diagnostics_of(loader, "compiler/builtin.gh", {})};
    CHECK(found.errors.empty());
}

TEST_CASE("Every public builtin declaration has a std home") {
    const auto source{sema::builtin_module_source({}, codegen::llvm_backend_hooks())};

    // The target's architecture family namespace (`x86`, `aarch64`, ...) exists only for that
    // target, and `CpuFeature` already names its feature enum
    const std::regex family{R"(\npub const (\w+) = struct \{\n    /// \w+ CPU features)"};
    std::string      family_name;
    if (std::smatch m; std::regex_search(source, m, family)) { family_name = m[1].str(); }

    const std::regex declaration{R"((?:^|\n)pub (?:weak )?const (\w+))"};
    usize            seen{0};
    for (auto it{std::sregex_iterator{source.begin(), source.end(), declaration}};
         it != std::sregex_iterator{};
         ++it) {
        const auto name{(*it)[1].str()};
        if (std::ranges::contains(HOOKS, name) || name == family_name) { continue; }
        ++seen;
        INFO(fmt::format("`builtin.{}` has no std alias: add one where users would look for it, "
                         "and list it in sema::STD_NAMES",
                         name));
        CHECK(
            std::ranges::contains(sema::STD_REEXPORTED_TYPE_NAMES, name, &sema::std_name::builtin));
    }
    CHECK(seen == sema::STD_REEXPORTED_TYPE_NAMES.size());
}

TEST_CASE("Each std alias is its builtin declaration") {
    std::string checks;
    for (const auto& alias : sema::STD_REEXPORTED_TYPE_NAMES) {
        const auto probed{probe_of(alias.builtin)};
        const auto held{[&](std::string_view name) {
            return fmt::format(fmt::runtime(probed.wrap), fmt::format("{}{}", name, probed.suffix));
        }};
        checks +=
            fmt::format("    if comptime ({} != {}) @compileError(\"{} is not builtin.{}\");\n",
                        held(fmt::format("builtin.{}", alias.builtin)),
                        held(alias.std_path),
                        alias.std_path,
                        alias.builtin);
    }

    tempfile root{"builtin_aliases.gh"};
    {
        std::ofstream out{root.path};
        fmt::print(out,
                   "import std;\n{}\npub const main = fn(): i32 {{\n{}    return 0;\n}};\n",
                   PROBE_DECLARATIONS,
                   checks);
    }

    mod::file_loader                                    loader;
    const std::pair<std::string, std::filesystem::path> std_lib{"std", UNWRAP(mod::find_stdlib())};
    const auto outcome{helpers::check_program(loader, root.path, {}, {&std_lib, 1})};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

namespace {

constexpr std::string_view NOT_UNWRAPPABLE{R"(
    const U = union(enum) { a: i32, b: void };
    pub const f = fn(u: U): i32 { return u!; };
    pub const main = fn(): i32 { return f(.{ .a = 0 }); };
)"};

} // namespace

TEST_CASE("A diagnostic names a builtin declaration by its std path where std is imported") {
    const auto with_std{
        helpers::messages_with_std(fmt::format("import std;\n{}", NOT_UNWRAPPABLE))};
    REQUIRE(!with_std.empty());
    // Which name the message uses is the behavior here, so it reads the name and no more
    CHECK(with_std.front().contains("'std.ops.Unwrappable'"));

    const auto without{helpers::messages_with_std(NOT_UNWRAPPABLE)};
    REQUIRE(!without.empty());
    CHECK(without.front().contains("'builtin.Unwrappable'"));
}

TEST_CASE("Every std name in the table is a std path") {
    for (const auto& name : sema::STD_REEXPORTED_TYPE_NAMES) {
        INFO(name.builtin);
        CHECK(name.std_path.starts_with("std."));
        CHECK(sema::std_path_of(name.builtin) == stdx::option<std::string_view>{name.std_path});
    }
}

TEST_CASE("Compile-time code reaching I/O in std is reported at the program's call into std") {
    const auto codes{helpers::codes_with_std(R"(
        import std;
        const real = fn(): i32 {
            if comptime {
                let mut ev = std.async.Loop.init(std.heap.comptime_allocator).unwrap();
                defer ev.deinit();
                return 0;
            } else {
                return 1;
            }
        };
        const R: i32 = real();
        pub const main = fn(): i32 { return R; };
    )")};
    REQUIRE(codes.size() == 1);
    CHECK(codes.front() == sema::error::COMPTIME_EVALUATION_FAILED);
}

TEST_CASE("A socket opened at compile time on a virtual loop is reported at the program's call") {
    const auto codes{helpers::codes_with_std(R"(
        import std;
        const dial = fn(): i32 {
            if comptime {
                let mut ev = std.async.Loop.init_virtual(std.heap.comptime_allocator);
                defer ev.deinit();
                let addr = std.net.Address.localhost(80);
                let made = ev.run(std.net.TcpStream.connect(&mut ev, addr));
                return if (made.is_ok()) 1 else 2;
            } else {
                return 0;
            }
        };
        const R: i32 = dial();
        pub const main = fn(): i32 { return R; };
    )")};
    REQUIRE(codes.size() == 1);
    CHECK(codes.front() == sema::error::COMPTIME_EVALUATION_FAILED);
}

} // namespace ghoti::tests
