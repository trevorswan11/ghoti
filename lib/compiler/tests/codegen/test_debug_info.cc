#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/DebugInfo/DIContext.h>
#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/harness/hooks.hh>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// `twice` on line 2 with its body on line 3, `main` on line 3 with its body on line 4. The helpers
// name the root `test.gh`
constexpr std::string_view MAIN{R"(
import "helper.gh" as helper;
pub const main = fn(): i32 {
    return helper.twice(21);
};
)"};
constexpr std::string_view HELPER{R"(
pub const twice = fn(x: i32): i32 {
    return x * 2;
};
)"};

// Whether `mod` verifies, its debug info included
[[nodiscard]] auto verifies(const llvm::Module& mod) -> bool {
    std::string              problems;
    llvm::raw_string_ostream out{problems};
    bool                     broken_debug_info{false};
    const bool               broken{llvm::verifyModule(mod, &out, &broken_debug_info)};
    INFO(problems);
    return !broken && !broken_debug_info;
}

// The names of every section in the object or image at `path`
[[nodiscard]] auto section_names(const std::filesystem::path& path) -> std::vector<std::string> {
    auto object{llvm::object::ObjectFile::createObjectFile(path.string())};
    REQUIRE(object);
    std::vector<std::string> names;
    for (const auto& section : object->getBinary()->sections()) {
        if (auto name{section.getName()}) { names.emplace_back(name->str()); }
    }
    return names;
}

} // namespace

TEST_CASE("Each function a program defines gets a subprogram in its own file at its declaration") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    auto mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    // The entry code has a `main` of its own, so each is found by its file too
    const auto subprogram_of{
        [&](std::string_view name, std::string_view file) -> const llvm::DISubprogram* {
            for (const auto& fn : *mod) {
                if (const auto* subprogram{fn.getSubprogram()};
                    subprogram && subprogram->getName() == llvm::StringRef{name} &&
                    subprogram->getFilename().ends_with(llvm::StringRef{file})) {
                    return subprogram;
                }
            }
            return nullptr;
        }};
    const auto* twice{subprogram_of("twice", "helper.gh")};
    REQUIRE(twice != nullptr);
    CHECK(twice->getLine() == 2);
    const auto* entry{subprogram_of("main", helpers::TEST_FILENAME)};
    REQUIRE(entry != nullptr);
    CHECK(entry->getLine() == 3);

    // The multiply is where it is written
    bool body_line{false};
    for (const auto& fn : *mod) {
        if (fn.getSubprogram() != twice) { continue; }
        for (const auto& block : fn) {
            for (const auto& inst : block) {
                const auto& at{inst.getDebugLoc()};
                body_line = body_line || (at && at.getLine() == 3 && at->getScope() == twice);
            }
        }
    }
    CHECK(body_line);
}

TEST_CASE("Debug info survives closures and the C ABI's rewrites, unoptimized and optimized") {
    codegen::llvm_scope   scope;
    stdx::untracked_scope untracked_guard;

    // A thin function passed as an erased one goes through a trampoline made mid-function, and a
    // struct passed by value to a C function is rewritten after lowering
    constexpr auto input = R"(
        const twice = fn(x: i32): i32 { return x * 2; };
        const apply = fn(f: fn(x: i32): i32, v: i32): i32 { return f(v); };
        const Triple = extern struct { a: i64, b: i64, c: i64 };
        const sum = fn(t: Triple) callconv(.c): i64 { return t.a + t.b + t.c; };
        pub const main = fn(): i32 {
            let mut offset: i32 = 1;
            let add = fn(x: i32): i32 { return x + offset; };
            const t: Triple = .{ .a = 1, .b = 2, .c = 3 };
            return apply(twice, 4) + apply(add, 2) + @intCast(i32, sum(t));
        };
    )";
    const auto     level{GENERATE(codegen::opt_level::O0, codegen::opt_level::O2)};
    CAPTURE(level);

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};
    auto              mod{UNWRAP(
        helpers::emit_llvm_ir_executable(*ctx, context, {.level = level, .debug_info = true}))};
    CHECK(verifies(*mod));

    // And the program it makes still runs
    auto           run{helpers::checked_program(input)};
    const tempfile exe{std::in_place,
                       fmt::format("{}.exe", tempfile::make_temp_path("test_debug_run").string())};
    const codegen::target_options    target_opts{.level = level};
    const codegen::optimizer_options opt_opts{.level = level, .debug_info = true};
    REQUIRE(helpers::emit_executable(*run, context, exe.path, target_opts, opt_opts));
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 17);
}

TEST_CASE("An image keeps its debug info where the target's debuggers look for it") {
    codegen::llvm_scope   scope;
    stdx::untracked_scope untracked_guard;

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "wasm32-unknown-unknown")};
    CAPTURE(triple_str);
    const llvm::Triple            triple{std::string{triple_str}};
    const codegen::target_options target_opts{.triple_str = std::string{triple_str}};

    const auto build{[&](bool debug_info) {
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
        const tempfile    exe{
            std::in_place,
            fmt::format("{}.exe", tempfile::make_temp_path("test_debug_image").string())};
        auto linker_opts{helpers::default_linker_options()};
        linker_opts.debug_info = debug_info;
        REQUIRE(helpers::emit_executable(
            *ctx, context, exe.path, target_opts, {.debug_info = debug_info}, linker_opts));

        auto pdb{exe.path};
        pdb.replace_extension(".pdb");
        const bool      has_pdb{std::filesystem::exists(pdb)};
        std::error_code ec;
        std::filesystem::remove(pdb, ec);
        if (triple.isWindowsMSVCEnvironment()) { return has_pdb; }
        return std::ranges::contains(section_names(exe.path), ".debug_info") &&
               std::ranges::contains(section_names(exe.path), ".debug_line");
    }};
    CHECK(build(true));
    CHECK_FALSE(build(false));
}

TEST_CASE("A macOS object carries its DWARF for the link's debug map") {
    codegen::llvm_scope   scope;
    stdx::untracked_scope untracked_guard;

    llvm::LLVMContext             context;
    auto                          ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    const tempfile                object{"test_debug_macho.o"};
    const codegen::target_options target_opts{.triple_str = "arm64-apple-macos"};
    REQUIRE(helpers::emit_object(*ctx, context, object, target_opts, {.debug_info = true}));
    CHECK(std::ranges::contains(section_names(object.path), "__debug_info"));
    CHECK(std::ranges::contains(section_names(object.path), "__debug_line"));
}

TEST_CASE("The line table of an image leads back to the line a function's code is on") {
    codegen::llvm_scope   scope;
    stdx::untracked_scope untracked_guard;

    llvm::LLVMContext             context;
    auto                          ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    const tempfile                exe{"test_debug_lines"};
    const codegen::target_options target_opts{.triple_str = "x86_64-unknown-linux-gnu"};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, target_opts, {.debug_info = true}));

    auto object{llvm::object::ObjectFile::createObjectFile(exe.path.string())};
    REQUIRE(object);
    const auto dwarf{llvm::DWARFContext::create(*object->getBinary())};
    bool       found{false};
    for (const auto& unit : dwarf->compile_units()) {
        const auto* table{dwarf->getLineTableForUnit(unit.get())};
        if (table == nullptr) { continue; }
        for (const auto& row : table->Rows) {
            std::string file;
            DISCARD(table->getFileNameByIndex(
                row.File, "", llvm::DILineInfoSpecifier::FileLineInfoKind::AbsoluteFilePath, file));
            found = found || (row.Line == 3 && file.ends_with("helper.gh"));
        }
    }
    CHECK(found);
}

} // namespace ghoti::tests
