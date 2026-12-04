#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>

#include "compiler/module/file_loader.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/context.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

// Where std gives a `builtin` declaration to users. `probe` follows both names in the check that
// they are one declaration: arguments for a type constructor, a field path for a value.
struct std_alias {
    std::string_view name;
    std::string_view std_path;
    std::string_view probe{};
};

constexpr std::array ALIASES{
    std_alias{"Option", "std.Option", "(i32)"},
    std_alias{"Result", "std.Result", "(i32, bool)"},
    std_alias{"SourceLocation", "std.SourceLocation"},
    std_alias{"Order", "std.cmp.Order"},
    std_alias{"PartialEquatable", "std.cmp.PartialEquatable"},
    std_alias{"Equatable", "std.cmp.Equatable"},
    std_alias{"PartialComparable", "std.cmp.PartialComparable"},
    std_alias{"Comparable", "std.cmp.Comparable"},
    std_alias{"Skip", "std.cmp.Skip"},
    std_alias{"Flow", "std.ops.Flow", "(i32, bool)"},
    std_alias{"Unwrappable", "std.ops.Unwrappable"},
    std_alias{"Rewrappable", "std.ops.Rewrappable"},
    std_alias{"TypeInfo", "std.meta.TypeInfo"},
    std_alias{"IntInfo", "std.meta.IntInfo"},
    std_alias{"FloatInfo", "std.meta.FloatInfo"},
    std_alias{"PointerInfo", "std.meta.PointerInfo"},
    std_alias{"SliceInfo", "std.meta.SliceInfo"},
    std_alias{"ArrayInfo", "std.meta.ArrayInfo"},
    std_alias{"VectorInfo", "std.meta.VectorInfo"},
    std_alias{"StructInfo", "std.meta.StructInfo"},
    std_alias{"StructFieldInfo", "std.meta.StructFieldInfo"},
    std_alias{"UnionInfo", "std.meta.UnionInfo"},
    std_alias{"UnionFieldInfo", "std.meta.UnionFieldInfo"},
    std_alias{"EnumInfo", "std.meta.EnumInfo"},
    std_alias{"EnumFieldInfo", "std.meta.EnumFieldInfo"},
    std_alias{"FnInfo", "std.meta.FnInfo"},
    std_alias{"Signedness", "std.meta.Signedness"},
    std_alias{"CallConv", "std.meta.CallConv"},
    std_alias{"CallModifier", "std.meta.CallModifier"},
    std_alias{"Inline", "std.meta.Inline"},
    std_alias{"BranchHint", "std.meta.BranchHint"},
    std_alias{"Visibility", "std.meta.Visibility"},
    std_alias{"Linkage", "std.meta.Linkage"},
    std_alias{"ExportOptions", "std.meta.ExportOptions"},
    std_alias{"Os", "std.target.Os"},
    std_alias{"Arch", "std.target.Arch"},
    std_alias{"Abi", "std.target.Abi"},
    std_alias{"Family", "std.target.Family"},
    std_alias{"Endian", "std.target.Endian"},
    std_alias{"OptimizeMode", "std.target.OptimizeMode"},
    std_alias{"Cpu", "std.cpu.Cpu"},
    std_alias{"CpuFeature", "std.cpu.CpuFeature"},
    std_alias{"CpuFeatureSet", "std.cpu.CpuFeatureSet"},
    std_alias{"cpu", "std.cpu.target", ".model.len"},
    std_alias{"MemoryOrder", "std.atomic.MemoryOrder"},
    std_alias{"AtomicRmwOp", "std.atomic.AtomicRmwOp"},
    std_alias{"ReduceOp", "std.simd.ReduceOp"},
    std_alias{"Test", "std.testing.Test"},
    std_alias{"ExitCode", "std.process.ExitCode"},
};

// Functions a program overrides by declaring its own, which nothing calls by name
constexpr std::array HOOKS{std::string_view{"test_runner"},
                           std::string_view{"panic_handler"},
                           std::string_view{"assert_handler"},
                           std::string_view{"expect_handler"},
                           std::string_view{"require_handler"},
                           std::string_view{"skip_handler"}};

} // namespace

TEST_CASE("Every public builtin declaration has a std home") {
    const auto source{sema::builtin_module_source({})};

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
                         "and list it in ALIASES",
                         name));
        CHECK(std::ranges::contains(ALIASES, name, &std_alias::name));
    }
    CHECK(seen == ALIASES.size());
}

TEST_CASE("Each std alias is its builtin declaration") {
    std::string checks;
    for (const auto& alias : ALIASES) {
        checks += fmt::format("    if comptime (builtin.{0}{2} != {1}{2}) "
                              "@compileError(\"{1} is not builtin.{0}\");\n",
                              alias.name,
                              alias.std_path,
                              alias.probe);
    }

    tempfile root{"builtin_aliases.gh"};
    {
        std::ofstream out{root.path};
        fmt::print(
            out, "import std;\n\npub const main = fn(): i32 {{\n{}    return 0;\n}};\n", checks);
    }

    mod::file_loader                                    loader;
    const std::pair<std::string, std::filesystem::path> std_lib{"std", UNWRAP(mod::find_stdlib())};
    const auto outcome{helpers::check_program(loader, root.path, {}, {&std_lib, 1})};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

} // namespace ghoti::tests
