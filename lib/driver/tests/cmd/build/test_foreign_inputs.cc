#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/codegen/foreign_input.hh"
#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "ghoti/config.h"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view ADD_IR{R"(
define i32 @add(i32 %a, i32 %b) {
  %sum = add i32 %a, %b
  ret i32 %sum
}
)"};

constexpr std::string_view CALLS_ADD{R"(
extern const add: fn(a: i32, b: i32): i32;

pub const main = fn(): i32 {
    return add(40, 2);
};
)"};

[[nodiscard]] auto exe_name(std::string_view stem) -> std::string {
    return std::string{stem} +
           std::string{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE)};
}

[[nodiscard]] auto run(const std::filesystem::path& exe) -> u32 {
    return UNWRAP(spawn_child(mock_argv{exe.string()}));
}

} // namespace

TEST_CASE("An input's kind is told by its extension") {
    using enum codegen::input_kind;
    CHECK(codegen::input_kind_of("main.gh") == GHOTI);
    CHECK(codegen::input_kind_of("no_extension") == GHOTI);
    CHECK(codegen::input_kind_of("a.o") == OBJECT);
    CHECK(codegen::input_kind_of("a.OBJ") == OBJECT);
    CHECK(codegen::input_kind_of("liba.a") == ARCHIVE);
    CHECK(codegen::input_kind_of("a.lib") == ARCHIVE);
    CHECK(codegen::input_kind_of("a.s") == ASSEMBLY);
    CHECK(codegen::input_kind_of("a.S") == PREPROCESSED_ASSEMBLY);
    CHECK(codegen::input_kind_of("a.ll") == LLVM_IR);
    CHECK(codegen::input_kind_of("a.bc") == LLVM_IR);
}

TEST_CASE("Build inputs are sorted into the source and what links beside it") {
    std::ostringstream err;

    SECTION("Positional inputs come before --object ones") {
        mock_argv args{"ghoti", "build-exe", "first.o", "main.gh", "impl.s", "--object", "last.ll"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        auto         cmd{UNWRAP(parser.parse())};
        const auto&  opts{UNWRAP(cmd->as_opt<cmd::build_exe>()).get_opts()};
        CHECK(opts.input_path == "main.gh");
        CHECK(opts.extra_objects ==
              std::vector<std::filesystem::path>{"first.o", "impl.s", "last.ll"});
    }

    SECTION("Without a source, the output is named after the first input") {
        mock_argv    args{"ghoti", "build-obj", "impl.s"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        auto         cmd{UNWRAP(parser.parse())};
        const auto&  opts{UNWRAP(cmd->as_opt<cmd::build_obj>()).get_opts()};
        CHECK(opts.input_path.empty());
        CHECK(opts.output_path.stem() == "impl");
        CHECK(opts.output_path.extension() ==
              codegen::get_default_output_extension(codegen::output_type::OBJECT));
    }

    SECTION("Two ghoti sources") {
        mock_argv    args{"ghoti", "build-exe", "a.gh", "b.gh"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'a.gh' and 'b.gh' are both ghoti source files"));
    }

    SECTION("Assembly that needs a preprocessor") {
        mock_argv    args{"ghoti", "build-exe", "main.gh", "impl.S"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::UNSUPPORTED_INPUT);
        CHECK(err.view().contains("'impl.S' needs a C preprocessor"));
    }

    SECTION("An object can't take a second input") {
        mock_argv    args{"ghoti", "build-obj", "main.gh", "--object", "other.o"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'other.o' can't be combined with 'main.gh'"));
    }

    SECTION("An object isn't built from an object") {
        mock_argv    args{"ghoti", "build-obj", "other.o"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'other.o' is already built"));
    }

    SECTION("A static library takes no archive") {
        mock_argv    args{"ghoti", "build-lib", "main.gh", "libother.a"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'libother.a' is an archive"));
    }

    SECTION("A dump needs a ghoti program") {
        mock_argv    args{"ghoti", "build-obj", "impl.ll", "--emit-gir", "out.gir"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'--emit-gir' dumps a ghoti program"));
    }

    SECTION("run starts from ghoti source") {
        mock_argv    args{"ghoti", "run", "impl.ll"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::MISSING_INPUT_FILE);
        CHECK(err.view().contains("'ghoti run' needs a ghoti source file"));
    }
}

TEST_CASE("LLVM IR is compiled and linked into a ghoti program") {
    codegen::llvm_scope scope;
    tempdir             dir{"foreign_ir"};
    dir.write("add.ll", ADD_IR);
    dir.write("main.gh", CALLS_ADD);
    const auto exe{dir.path / exe_name("main")};

    cmd::build_exe cmd{{
        .input_path    = dir.path / "main.gh",
        .output_path   = exe,
        .extra_objects = {dir.path / "add.ll"},
    }};
    REQUIRE(cmd.execute());
    CHECK(run(exe) == 42);
    // The object the IR became is gone with the build
    CHECK_FALSE(path_utils::exists(dir.path / "main.in0.tmp.o"));
}

TEST_CASE("A static library is archived from inputs with no ghoti source") {
    codegen::llvm_scope scope;
    tempdir             dir{"foreign_archive"};
    dir.write("add.ll", ADD_IR);
    dir.write("main.gh", CALLS_ADD);

    // The object is built from the IR alone, then archived alone
    const auto     object{dir.path / "add.o"};
    cmd::build_obj obj_cmd{{.output_path = object, .extra_objects = {dir.path / "add.ll"}}};
    REQUIRE(obj_cmd.execute());
    REQUIRE(path_utils::is_file(object));

    const auto     archive{dir.path / "libadd.a"};
    cmd::build_lib lib_cmd{{.output_path = archive, .extra_objects = {object}}};
    REQUIRE(lib_cmd.execute());
    REQUIRE(path_utils::is_file(archive));

    const auto     exe{dir.path / exe_name("main")};
    cmd::build_exe exe_cmd{{
        .input_path    = dir.path / "main.gh",
        .output_path   = exe,
        .extra_objects = {archive},
    }};
    REQUIRE(exe_cmd.execute());
    CHECK(run(exe) == 42);
}

TEST_CASE("Broken foreign inputs are reported with their file") {
    codegen::llvm_scope scope;
    tempdir             dir{"foreign_errors"};
    std::ostringstream  err;

    SECTION("LLVM IR that doesn't parse") {
        dir.write("bad.ll", "define i32 @f() {\n  ret i33 0\n}\n");
        cmd::build_obj cmd{
            {.output_path = dir.path / "bad.o", .extra_objects = {dir.path / "bad.ll"}}, err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(err.view().contains("bad.ll:2:"));
    }

    SECTION("LLVM IR for another architecture") {
        dir.write("other.ll", "target triple = \"wasm32-unknown-unknown\"\n");
        cmd::build_obj cmd{{.output_path   = dir.path / "other.o",
                            .target_opts   = {.triple_str = "x86_64-unknown-linux-gnu"},
                            .extra_objects = {dir.path / "other.ll"}},
                           err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(err.view().contains("is LLVM IR for 'wasm32-unknown-unknown'"));
    }

    SECTION("Assembly the assembler refuses") {
        dir.write("bad.s", "    .text\n    not_an_instruction %eax\n");
        cmd::build_obj cmd{{.output_path   = dir.path / "bad.o",
                            .target_opts   = {.triple_str = "x86_64-unknown-linux-gnu"},
                            .extra_objects = {dir.path / "bad.s"}},
                           err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(err.view().contains("bad.s:2:"));
        CHECK_FALSE(err.view().contains("<inline asm>"));
    }

    SECTION("A missing file") {
        cmd::build_obj cmd{
            {.output_path = dir.path / "gone.o", .extra_objects = {dir.path / "gone.s"}}, err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }
}

#if GHOTI_ASM_HOST_X86_64

TEST_CASE("Assembly is assembled and linked into a ghoti program") {
    codegen::llvm_scope scope;
    tempdir             dir{"foreign_asm"};
#    if GHOTI_APPLE
    constexpr std::string_view symbol{"_answer"};
#    else
    constexpr std::string_view symbol{"answer"};
#    endif
    dir.write("answer.s",
              std::string{"    .text\n    .globl "} + std::string{symbol} + "\n" +
                  std::string{symbol} + ":\n    movl $42, %eax\n    ret\n");
    dir.write("main.gh", R"(
extern const answer: fn(): i32;

pub const main = fn(): i32 {
    return answer();
};
)");

    const auto     exe{dir.path / exe_name("main")};
    cmd::build_exe cmd{{
        .input_path    = dir.path / "main.gh",
        .output_path   = exe,
        .extra_objects = {dir.path / "answer.s"},
    }};
    REQUIRE(cmd.execute());
    CHECK(run(exe) == 42);
}

#endif

#if GHOTI_WINDOWS

// With no ghoti source there is no entry code, so the inputs bring the entry point themselves
TEST_CASE("An executable is linked from inputs with no ghoti source") {
    codegen::llvm_scope scope;
    tempdir             dir{"foreign_exe"};
    // A mingw `main` calls `__main`, which a C runtime would otherwise bring
    dir.write("entry.ll", R"(
define void @__main() {
  ret void
}

define i32 @main() {
  ret i32 7
}
)");

    const auto     exe{dir.path / exe_name("entry")};
    cmd::build_exe cmd{{.output_path = exe, .extra_objects = {dir.path / "entry.ll"}}};
    REQUIRE(cmd.execute());
    CHECK(run(exe) == 7);
}

#endif

} // namespace ghoti::tests
