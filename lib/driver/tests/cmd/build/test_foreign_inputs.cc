#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "codegen/foreign_input.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/target.hh"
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
#include "target/options.hh"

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
    CHECK(codegen::input_kind_of("libz.so") == SHARED_LIBRARY);
    CHECK(codegen::input_kind_of("libz.so.1.3.1") == SHARED_LIBRARY);
    CHECK(codegen::input_kind_of("libz.dylib") == SHARED_LIBRARY);
    CHECK(codegen::input_kind_of("z.DLL") == SHARED_LIBRARY);
    CHECK(codegen::input_kind_of("libSystem.tbd") == SHARED_LIBRARY);
    CHECK(codegen::input_kind_of("notes.so.txt") == GHOTI);
    CHECK(codegen::input_kind_of("helper.c") == C_SOURCE);
    CHECK(codegen::input_kind_of("helper.h") == FOREIGN_SOURCE);
    CHECK(codegen::input_kind_of("helper.cpp") == FOREIGN_SOURCE);
    CHECK(codegen::input_kind_of("boot.asm") == FOREIGN_SOURCE);
}

TEST_CASE("Build inputs are sorted into the source and what links beside it") {
    std::ostringstream err;

    SECTION("Positional inputs come before --object ones") {
        const mock_argv args{
            "ghoti", "build-exe", "first.o", "main.gh", "impl.s", "--object", "last.ll"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        auto         cmd{UNWRAP(parser.parse())};
        const auto&  opts{UNWRAP(cmd->as_opt<cmd::build_exe>()).get_opts()};
        CHECK(opts.input_path == "main.gh");
        CHECK(opts.extra_objects ==
              std::vector<std::filesystem::path>{"first.o", "impl.s", "last.ll"});
    }

    SECTION("Without a source, the output is named after the first input, in `ghoti-out`") {
        const mock_argv args{"ghoti", "build-obj", "impl.s"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::build_obj>()).get_opts()};
        CHECK(opts.input_path.empty());
        CHECK(opts.output_path.parent_path() == "ghoti-out");
        CHECK(opts.output_path.stem() == "impl");
        CHECK(opts.output_path.extension() ==
              codegen::get_default_output_extension(codegen::output_type::OBJECT));
    }

    SECTION("Two ghoti sources") {
        const mock_argv args{"ghoti", "build-exe", "a.gh", "b.gh"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'a.gh' and 'b.gh' are both ghoti source files"));
    }

    SECTION("Assembly that needs a preprocessor") {
        const mock_argv args{"ghoti", "build-exe", "main.gh", "impl.S"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::UNSUPPORTED_INPUT);
        CHECK(err.view().contains("'impl.S' needs a C preprocessor"));
    }

    SECTION("Source another compiler builds") {
        const mock_argv args{"ghoti", "build-exe", "main.gh", "helper.cpp"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::UNSUPPORTED_INPUT);
        CHECK(err.view().contains("'helper.cpp' is C++, which ghoti doesn't compile"));
    }

    SECTION("C is compiled by the build, with the flags clang is handed") {
        const mock_argv args{
            "ghoti", "build-exe", "main.gh", "helper.c", "--c-flag=-fwrapv", "-DN=1"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        auto         cmd{UNWRAP(parser.parse())};
        const auto&  opts{UNWRAP(cmd->as_opt<cmd::build_exe>()).get_opts()};
        CHECK(opts.input_path == "main.gh");
        CHECK(opts.extra_objects == std::vector<std::filesystem::path>{"helper.c"});
        CHECK(opts.c_headers.flags == std::vector<std::string>{"-fwrapv"});
        CHECK(opts.c_headers.defines == std::vector<std::string>{"N=1"});
    }

    SECTION("A shared library links like any other input") {
        const mock_argv args{"ghoti", "build-exe", "main.gh", "libz.so.1", "libm.dylib"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::build_exe>()).get_opts()};
        CHECK(opts.input_path == "main.gh");
        CHECK(opts.extra_objects == std::vector<std::filesystem::path>{"libz.so.1", "libm.dylib"});
    }

    SECTION("--assembly and --llvm-ir name a file's kind where its extension doesn't") {
        const mock_argv args{"ghoti",
                             "build-exe",
                             "main.gh",
                             "--assembly",
                             "start.inc",
                             "--llvm-ir",
                             "generated.txt"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::build_exe>()).get_opts()};
        CHECK(opts.assembly_inputs == std::vector<std::filesystem::path>{"start.inc"});
        CHECK(opts.ir_inputs == std::vector<std::filesystem::path>{"generated.txt"});

        const auto others{opts.other_inputs()};
        REQUIRE(others.size() == 2);
        CHECK(others[0].kind == codegen::input_kind::ASSEMBLY);
        CHECK(others[1].kind == codegen::input_kind::LLVM_IR);
    }

    SECTION("An object can't hold a library") {
        const mock_argv args{"ghoti", "build-obj", "main.gh", "libother.a"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("an object file can't hold the library 'libother.a'"));
    }

    SECTION("An object isn't built from one object alone") {
        const mock_argv args{"ghoti", "build-obj", "other.o"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'other.o' is already built"));
    }

    SECTION("A static library takes an archive's members, but no shared library") {
        const mock_argv taken{"ghoti", "build-lib", "main.gh", "libother.a"};
        clap::parser    takes{taken.argc(), taken.argv(), err, false};
        CHECK(UNWRAP(takes.parse())->is<cmd::build_lib>());

        const mock_argv args{"ghoti", "build-lib", "main.gh", "libother.so"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'libother.so' is a shared library"));
    }

    SECTION("With no source, LLVM IR and assembly are shown of one LLVM IR input only") {
        const mock_argv shown{"ghoti", "build-obj", "impl.ll", "--emit-asm=impl.s"};
        clap::parser    shows{shown.argc(), shown.argv(), err, false};
        CHECK(UNWRAP(shows.parse())->is<cmd::build_obj>());

        const mock_argv args{"ghoti", "build-obj", "impl.s", "--emit-llvm-ir=impl.ll"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'--emit-llvm-ir' shows one program's code"));
    }

    SECTION("A dump needs a ghoti program") {
        const mock_argv args{"ghoti", "build-obj", "impl.ll", "--emit-gir=out.gir"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::CONFLICTING_OPTIONS);
        CHECK(err.view().contains("'--emit-gir' dumps a ghoti program"));
    }

    SECTION("run starts from ghoti source") {
        const mock_argv args{"ghoti", "run", "impl.ll"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::MISSING_INPUT_FILE);
        CHECK(err.view().contains("'ghoti run' needs a ghoti source file"));
    }
}

TEST_CASE("LLVM IR is compiled and linked into a ghoti program") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_ir"};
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
    // The object the IR became was never written beside the output
    for (const auto& entry : std::filesystem::directory_iterator{dir.path}) {
        CHECK(entry.path().extension() != ".o");
    }
}

TEST_CASE("A static library is archived from inputs with no ghoti source") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_archive"};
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

TEST_CASE("A static library takes the members of an archive it is given") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_flatten"};
    dir.write("add.ll", ADD_IR);
    dir.write("twice.ll", "define i32 @twice(i32 %a) {\n  %r = shl i32 %a, 1\n  ret i32 %r\n}\n");
    dir.write("main.gh", R"(
extern const add: fn(a: i32, b: i32): i32;
extern const twice: fn(a: i32): i32;

pub const main = fn(): i32 {
    return add(twice(20), 2);
};
)");

    const auto     inner{dir.path / "libadd.a"};
    cmd::build_lib inner_cmd{{.output_path = inner, .extra_objects = {dir.path / "add.ll"}}};
    REQUIRE(inner_cmd.execute());

    // `add` reaches the program only if the outer archive holds it as a member of its own
    const auto     outer{dir.path / "libboth.a"};
    cmd::build_lib outer_cmd{
        {.output_path = outer, .extra_objects = {inner, dir.path / "twice.ll"}}};
    REQUIRE(outer_cmd.execute());

    const auto     exe{dir.path / exe_name("main")};
    cmd::build_exe exe_cmd{{
        .input_path    = dir.path / "main.gh",
        .output_path   = exe,
        .extra_objects = {outer},
    }};
    REQUIRE(exe_cmd.execute());
    CHECK(run(exe) == 42);
}

TEST_CASE("--llvm-ir compiles a file as LLVM IR whatever it is called") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_forced"};
    dir.write("generated.txt", ADD_IR);
    dir.write("main.gh", CALLS_ADD);

    const auto     exe{dir.path / exe_name("main")};
    cmd::build_exe cmd{{
        .input_path  = dir.path / "main.gh",
        .output_path = exe,
        .ir_inputs   = {dir.path / "generated.txt"},
    }};
    REQUIRE(cmd.execute());
    CHECK(run(exe) == 42);
}

TEST_CASE("An archive's members are searched for calls into compiler_rt") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_rt"};
    // A 128-bit division is a call into compiler_rt on every target
    dir.write("wide.ll", R"(
define i64 @wide_div(i64 %a, i64 %b) {
  %x = zext i64 %a to i128
  %y = zext i64 %b to i128
  %m = mul i128 %x, 18446744073709551629
  %q = udiv i128 %m, %y
  %r = lshr i128 %q, 64
  %t = trunc i128 %r to i64
  ret i64 %t
}
)");
    dir.write("main.gh", R"(
extern const wide_div: fn(a: u64, b: u64): u64;

pub const main = fn(): i32 {
    return @intCast(i32, wide_div(84, 2));
};
)");

    const auto     archive{dir.path / "libwide.a"};
    cmd::build_lib lib_cmd{{.output_path = archive, .extra_objects = {dir.path / "wide.ll"}}};
    REQUIRE(lib_cmd.execute());

    const auto     exe{dir.path / exe_name("main")};
    cmd::build_exe exe_cmd{{
        .input_path    = dir.path / "main.gh",
        .output_path   = exe,
        .extra_objects = {archive},
    }};
    REQUIRE(exe_cmd.execute());
    CHECK(run(exe) == 42);
}

TEST_CASE("build-obj merges its inputs into one object where the target's linker can") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_merge"};
    dir.write("add.ll", ADD_IR);
    dir.write("lib.gh", R"(
extern const add: fn(a: i32, b: i32): i32;

export const add_three = fn(a: i32, b: i32, c: i32): i32 {
    return add(add(a, b), c);
};
)");
    dir.write("main.gh", R"(
extern const add_three: fn(a: i32, b: i32, c: i32): i32;

pub const main = fn(): i32 {
    return add_three(40, 1, 1);
};
)");
    std::ostringstream err;

    SECTION("An ELF target's objects merge, and the one object links as both did") {
        const target::target_options target{.triple_str = "x86_64-unknown-linux-gnu"};
        const auto                   merged{dir.path / "merged.o"};
        cmd::build_obj               obj_cmd{{.input_path    = dir.path / "lib.gh",
                                              .output_path   = merged,
                                              .target_opts   = target,
                                              .extra_objects = {dir.path / "add.ll"}},
                                             err};
        REQUIRE(obj_cmd.execute());
        // Nothing of the merge is left beside what was asked for
        CHECK_FALSE(path_utils::exists(dir.path / "merged.own.tmp.o"));

        const auto     exe{dir.path / "main"};
        cmd::build_exe exe_cmd{{.input_path    = dir.path / "main.gh",
                                .output_path   = exe,
                                .target_opts   = target,
                                .extra_objects = {merged}},
                               err};
        INFO(err.view());
        REQUIRE(exe_cmd.execute());
        CHECK(std::filesystem::file_size(exe) > 0);
    }

    SECTION("A COFF target's linker has no such step") {
        cmd::build_obj cmd{{.input_path    = dir.path / "lib.gh",
                            .output_path   = dir.path / "merged.obj",
                            .target_opts   = {.triple_str = "x86_64-pc-windows-msvc"},
                            .extra_objects = {dir.path / "add.ll"}},
                           err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(err.view().contains("objects can't be merged into one for"));
    }
}

TEST_CASE("With no ghoti source, the one LLVM IR input's IR, bitcode and assembly can be written") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_dumps"};
    dir.write("add.ll", ADD_IR);

    cmd::build_obj cmd{{.output_path       = dir.path / "add.o",
                        .extra_objects     = {dir.path / "add.ll"},
                        .emit_llvm_ir_path = dir.path / "out.ll",
                        .emit_llvm_bc_path = dir.path / "out.bc",
                        .emit_asm_path     = dir.path / "out.s"}};
    REQUIRE(cmd.execute());
    CHECK(path_utils::is_file(dir.path / "add.o"));

    const auto slurp{[](const std::filesystem::path& p) {
        const std::ifstream in{p, std::ios::binary};
        std::stringstream   ss;
        ss << in.rdbuf();
        return ss.str();
    }};
    CHECK(slurp(dir.path / "out.ll").contains("define i32 @add("));
    CHECK(slurp(dir.path / "out.s").contains("add"));
    const auto bitcode{slurp(dir.path / "out.bc")};
    CHECK((bitcode.starts_with("BC\xC0\xDE") || bitcode.starts_with("\xDE\xC0\x17\x0B")));
}

TEST_CASE("An executable of inputs alone needs one of them to bring the entry point") {
    const codegen::llvm_scope    scope;
    const tempdir                dir{"foreign_entry"};
    const target::target_options target{.triple_str = "x86_64-unknown-linux-gnu"};
    std::ostringstream           err;

    SECTION("None does") {
        dir.write("add.ll", ADD_IR);
        cmd::build_exe cmd{{.output_path   = dir.path / "prog",
                            .target_opts   = target,
                            .extra_objects = {dir.path / "add.ll"}},
                           err};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
        CHECK(err.view().contains("none of the inputs defines '_start'"));
        CHECK(err.view().contains("with no ghoti source there is no entry code"));
    }

    SECTION("Assembly does") {
        dir.write("start.s", R"(
    .text
    .globl _start
_start:
    movl $60, %eax
    movl $7, %edi
    syscall
)");
        cmd::build_exe cmd{{.output_path   = dir.path / "prog",
                            .target_opts   = target,
                            .extra_objects = {dir.path / "start.s"}},
                           err};
        INFO(err.view());
        REQUIRE(cmd.execute());
        CHECK(std::filesystem::file_size(dir.path / "prog") > 0);
    }
}

TEST_CASE("Broken foreign inputs are reported with their file") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_errors"};
    std::ostringstream        err;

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
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_asm"};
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
    const codegen::llvm_scope scope;
    const tempdir             dir{"foreign_exe"};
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
