#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <gsl/util>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "ghoti/config.h"
#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/file_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "support/bin_utils.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

// Pulls the inline-asm template string out of a naked `_start`
[[nodiscard]] auto start_asm_text(llvm::Function& start_fn) -> std::string {
    REQUIRE_FALSE(start_fn.empty());
    const auto& call{UNWRAP(llvm::dyn_cast<llvm::CallInst>(&start_fn.getEntryBlock().front()))};
    const auto& inline_asm{UNWRAP(llvm::dyn_cast<llvm::InlineAsm>(call.getCalledOperand()))};
    return std::string{inline_asm.getAsmString()};
}

// Whether the program builds as an executable, which needs a valid `pub` `main`
[[nodiscard]] auto builds_executable(helpers::sema_test_context& ctx) -> bool {
    llvm::LLVMContext context;
    return static_cast<bool>(helpers::emit_llvm_ir_executable(ctx, context));
}

struct lowered {
    stdx::box<helpers::sema_test_context> ctx;
    stdx::box<llvm::Module>               mod;
};

// Analyzes `source` for `triple_str`, where the entry code is chosen, and lowers it there
[[nodiscard]] auto lower_for_triple(std::string_view   source,
                                    llvm::LLVMContext& context,
                                    std::string_view   triple_str) -> lowered {
    auto                             ctx{helpers::program(source, {}, triple_str)};
    const target::target_options     target_opts{.triple_str = std::string{triple_str}};
    const auto                       machine{UNWRAP(codegen::create_target_machine(target_opts))};
    const codegen::optimizer_options opt_opts{.target_machine = machine.get()};
    auto mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context, opt_opts))};
    return {std::move(ctx), std::move(mod)};
}

// Lowers for `triple_str` and returns the diagnostic error kind, expecting failure.
[[nodiscard]] auto lower_error_for_triple(helpers::sema_test_context& ctx,
                                          llvm::LLVMContext&          context,
                                          std::string_view triple_str) -> codegen::error {
    const target::target_options     target_opts{.triple_str = std::string{triple_str}};
    const auto                       machine{UNWRAP(codegen::create_target_machine(target_opts))};
    const codegen::optimizer_options opt_opts{.target_machine = machine.get()};
    return UNWRAP_ERR(helpers::emit_llvm_ir_executable(ctx, context, opt_opts)).get_error();
}

// An error reported in a program's root, at the line it points to
struct root_error {
    usize       line{};
    std::string message;
};

// Analyzes `source` as a build of a program or its tests does, giving every error reported in it
[[nodiscard]] auto entry_errors(std::string_view source, bool testing = false)
    -> std::vector<root_error> {
    const tempdir dir{"entry_error"};
    dir.write("main.gh", source);

    mod::file_loader loader;
    const auto       run{helpers::analyze_files(
        loader, dir.path / "main.gh", {.testing = testing, .entry = true, .check_all = false})};

    std::vector<root_error> found;
    for (const auto& diag : run->out->diagnostics) {
        found.emplace_back<root_error>({UNWRAP(diag.location()).line, UNWRAP(diag.get_message())});
    }
    return found;
}

// The one error analyzing `source` reports
[[nodiscard]] auto entry_error(std::string_view source) -> root_error {
    auto found{entry_errors(source)};
    REQUIRE(found.size() == 1);
    return std::move(found.front());
}

// The 0-based line `source` declares `main` on
[[nodiscard]] auto main_line(std::string_view source) -> usize {
    const auto at{source.find("pub const main")};
    REQUIRE(at != std::string_view::npos);
    return static_cast<usize>(std::ranges::count(stdx::string::substr(source, 0, at), '\n'));
}

// A `Result` like `std.Result`, which a test program can't import
constexpr std::string_view result_type{R"(
const Res = fn(comptime T: type, comptime E: type): type {
    return union(enum) { ok: T, err: E };
};
impl(T: type, E: type) builtin.Unwrappable for Res(T, E) {
    const Output = T;
    const Residual = E;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? T, E) {
        return match (self) {
            .ok(|&mut? v|) => .{ .continue = v },
            .err(|e|) => .{ .break = e },
        };
    };
}
)"};

} // namespace

TEST_CASE("Main function entry validation") {
    SECTION("Valid main entry with fn(args: [][:0]u8): void passes") {
        auto ctx{helpers::checked_program(R"(
            pub const main = fn(args: [][:0]u8): void {
                return;
            };
        )")};
        CHECK(builds_executable(*ctx));
    }

    SECTION("Missing main function returns error") {
        auto ctx{helpers::checked_program(R"(
            pub const not_main = fn(args: [][:0]u8): void {
                return;
            };
        )")};
        CHECK_FALSE(builds_executable(*ctx));
    }

    SECTION("Private main function (not pub) returns error") {
        auto ctx{helpers::checked_program(R"(
            const main = fn(args: [][:0]u8): void {
                return;
            };
        )")};
        CHECK_FALSE(builds_executable(*ctx));
    }

    SECTION("Main with 0 params is valid") {
        auto ctx{helpers::checked_program(R"(
            pub const main = fn(): void {
                return;
            };
        )")};
        CHECK(builds_executable(*ctx));
    }

    SECTION("Main with 0 params and i32 return is valid") {
        auto ctx{helpers::checked_program(R"(
            pub const main = fn(): i32 {
                return 0;
            };
        )")};
        CHECK(builds_executable(*ctx));
    }

    SECTION("Main with i32 return is valid") {
        auto ctx{helpers::checked_program(R"(
            pub const main = fn(args: [][:0]u8): i32 {
                return 0;
            };
        )")};
        CHECK(builds_executable(*ctx));
    }
}

TEST_CASE("std/start.gh rejects a main it can't call") {
    const auto [source,
                message]{GENERATE(Catch::Generators::table<std::string_view, std::string_view>({
        {"pub const main = fn(args: [][:0]u8): bool { return true; };",
         "'main' must return 'void', 'noreturn', a 'builtin.ExitCode', or a 'Result' of them"},
        {"pub const main = fn(args: []u8): void {};",
         "'main' must take no parameters or one of type '[][:0]u8'"},
        {"pub const main = fn(a: [][:0]u8, b: i32): void {};",
         "'main' must take no parameters or one of type '[][:0]u8'"},
        {"pub const main = async fn(): i32 { return 0; };", "'main' can't be async"},
    }))};
    const auto error{entry_error(source)};
    CHECK(error.line == 0);
    CHECK(error.message.starts_with(message));
}

TEST_CASE("main returns anything implementing builtin.ExitCode") {
    const auto [source, code]{GENERATE(Catch::Generators::table<std::string_view, u32>({
        {"pub const main = fn(): u8 { return 9; };", 9},
        {"pub const main = fn(): i64 { return 0x1_0000_000A; };", 10},
        {R"(
            const Code = enum { ok, bad };
            impl builtin.ExitCode for Code {
                pub const to_exit_code = fn(&self): i32 { return if (*self == .bad) 11 else 0; };
            }
            pub const main = fn(): Code { return .bad; };
        )",
         11},
    }))};
    CHECK(helpers::compile_and_run(source) == code);
}

TEST_CASE("main returns a Result that exits with its value's or its error's code") {
    // An error whose code is 0 exits 0: the program's own word for what failure means
    const auto [main_fn, code]{GENERATE(Catch::Generators::table<std::string_view, u32>({
        {"pub const main = fn(): Res(void, u8) { return .{ .ok = {} }; };", 0},
        {"pub const main = fn(): Res(void, u8) { return .{ .err = 12 }; };", 12},
        {"pub const main = fn(): Res(i32, u8) { return .{ .ok = 13 }; };", 13},
        {"pub const main = fn(): Res(i32, u8) { return .{ .err = 14 }; };", 14},
        {"pub const main = fn(): Res(void, u8) { return .{ .err = 0 }; };", 0},
    }))};
    CHECK(helpers::compile_and_run(fmt::format("{}\n{}", result_type, main_fn)) == code);
}

TEST_CASE("main may never return") {
    // Only Windows has an exit call without libc; elsewhere it is enough that it compiles
    constexpr std::string_view source{R"(
        extern("kernel32", "ExitProcess") const ExitProcess: extern fn(
            code: u32,
        ) callconv(.winapi): noreturn;
        pub const main = fn(): noreturn { ExitProcess(16); };
    )"};
    CHECK(entry_errors(source).empty());
#if GHOTI_WINDOWS
    CHECK(helpers::compile_and_run(source) == 16);
#endif
}

TEST_CASE("std/start.gh rejects a Result main can't exit with") {
    const auto [main_fn,
                message]{GENERATE(Catch::Generators::table<std::string_view, std::string_view>({
        {"pub const main = fn(): Res(void, bool) { return .{ .ok = {} }; };",
         "the error 'main' returns must implement 'builtin.ExitCode'"},
        {"pub const main = fn(): Res(bool, u8) { return .{ .ok = true }; };",
         "the value 'main' returns in a 'Result' must be 'void' or implement "
         "'builtin.ExitCode'"},
    }))};
    const auto source{fmt::format("{}\n{}", result_type, main_fn)};
    const auto error{entry_error(source)};
    CHECK(error.line == main_line(source));
    CHECK(error.message.starts_with(message));
}

TEST_CASE("std/start.gh rejects a test_runner it can't call") {
    constexpr std::string_view source{R"(
        test "a" { @expect(true); }
        pub const test_runner = fn(args: [][:0]u8): i32 { _ = args; return 0; };
    )"};
    const auto                 errors{entry_errors(source, true)};
    REQUIRE(errors.size() == 1);
    CHECK(errors.front().line == 2);
    CHECK(errors.front().message.starts_with(
        "'test_runner' must have signature 'fn(args: [][:0]u8, tests: []Test): i32'"));
}

TEST_CASE("An entry point whose body makes a parameter compile-time says why") {
    const auto main_error{entry_error(R"(
        pub const main = fn(args: [][:0]u8): i32 {
            const n = args.len;
            return @intCast(n);
        };
    )")};
    CHECK(main_error.line == 1);
    CHECK(main_error.message.starts_with("'main' takes its parameters at runtime; 'args' is "
                                         "compile-time because the function reads it"));
    CHECK(main_error.message.ends_with("in a `const` initializer (use `let` to read it at "
                                       "runtime)"));

    const auto runner_errors{entry_errors(R"(
        test "a" { @expect(true); }
        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            const n = tests.len;
            _ = args;
            return @intCast(n);
        };
    )",
                                          true)};
    REQUIRE(runner_errors.size() == 1);
    CHECK(runner_errors.front().message.starts_with(
        "'test_runner' takes its parameters at runtime; 'tests' is compile-time"));
}

TEST_CASE("An executable enters through std/start.gh, which calls main") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto [ctx, llvm_mod]{lower_for_triple(R"(
        pub const main = fn(args: [][:0]u8): void {
            return;
        };
    )",
                                          context,
                                          "x86_64-apple-macosx")};

    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod, &os));

    // The program's `main` is renamed so the entry code's C `main(argc, argv)` can take the name
    const auto& ghoti_main_fn{UNWRAP(llvm_mod->getFunction("_ghoti_main"))};
    CHECK(ghoti_main_fn.getReturnType()->isVoidTy());
    // It uses ghoti's own convention, which takes the `args` slice as its pointer and length
    CHECK(ghoti_main_fn.getCallingConv() == llvm::CallingConv::Fast);
    REQUIRE(ghoti_main_fn.arg_size() == 2);
    CHECK(ghoti_main_fn.getArg(0)->getType()->isPointerTy());
    CHECK(ghoti_main_fn.getArg(1)->getType()->isIntegerTy(64));

    const auto& c_main_fn{UNWRAP(llvm_mod->getFunction("main"))};
    CHECK(c_main_fn.getReturnType()->isIntegerTy(32));
    CHECK(c_main_fn.arg_size() == 2);
    CHECK(c_main_fn.getArg(0)->getType()->isIntegerTy(32));
    CHECK(c_main_fn.getArg(1)->getType()->isPointerTy());
}

TEST_CASE("Windows entry wrapper with an args parameter emits valid, verifiable IR") {
    // Object emission alone needs no real sysroot; linking is covered in test_linker.cc.
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const main = fn(args: [][:0]u8): i32 {
            return @intCast(i32, args.len);
        };
    )")};

    const tempfile               out_file{"test_windows_args_obj"};
    const target::target_options target_opts{.triple_str = "x86_64-w64-windows-gnu"};
    CHECK(helpers::emit_object(*ctx, context, out_file, target_opts));
    CHECK(path_utils::exists(out_file));
}

TEST_CASE("Parameterless main function lowering") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const main = fn(): i32 {
            return 42;
        };
    )")};
    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context))};

    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod, &os));

    const auto& ghoti_main_fn{UNWRAP(llvm_mod->getFunction("_ghoti_main"))};
    CHECK(ghoti_main_fn.getReturnType()->isIntegerTy(32));
    CHECK(ghoti_main_fn.arg_size() == 0);
}

TEST_CASE("Linux executables get a freestanding _start that calls main and exits") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    struct arch_case {
        std::string_view triple;
        std::string_view argc_load;
        std::string_view call_main;
        std::string_view exit_nr;
        std::string_view syscall_insn;
    };
    const auto tc{GENERATE(
        arch_case{"x86_64-unknown-linux-gnu",
                  "(%rsp), %rdi",
                  "call __ghoti_linux_main",
                  "$$231, %eax",
                  "syscall"},
        arch_case{
            "aarch64-unknown-linux-gnu", "ldr x0, [sp]", "bl __ghoti_linux_main", "#94", "svc #0"},
        arch_case{"riscv64-unknown-linux-gnu",
                  "ld a0, 0(sp)",
                  "call __ghoti_linux_main",
                  "li a7, 94",
                  "ecall"},
        arch_case{"riscv32-unknown-linux-gnu",
                  "lw a0, 0(sp)",
                  "call __ghoti_linux_main",
                  "li a7, 94",
                  "ecall"},
        arch_case{"arm-unknown-linux-gnueabihf",
                  "ldr r0, [sp]",
                  "bl __ghoti_linux_main",
                  "#248",
                  "svc #0"},
        arch_case{"thumbv7-unknown-linux-gnueabihf",
                  "ldr r0, [sp]",
                  "bl __ghoti_linux_main",
                  "#248",
                  "svc #0"},
        arch_case{"loongarch64-unknown-linux-gnu",
                  "ld.d $$a0",
                  "bl __ghoti_linux_main",
                  "$$zero, 94",
                  "syscall 0"})};

    constexpr std::string_view source{R"(
        pub const main = fn(): i32 {
            return 1;
        };
    )"};
    auto [ctx, llvm_mod]{lower_for_triple(source, context, tc.triple)};
    auto& start_fn{UNWRAP(llvm_mod->getFunction("_start"))};
    CHECK(start_fn.hasFnAttribute(llvm::Attribute::Naked));

    const auto text{start_asm_text(start_fn)};
    CHECK(text.contains(tc.argc_load));
    CHECK(text.contains(tc.call_main));
    CHECK(text.contains(tc.exit_nr));
    CHECK(text.contains(tc.syscall_insn));

    // Run the whole `_start` InlineAsm -> MC -> object -> link path so a bad
    // mnemonic for this arch fails here rather than silently at `build-exe` time.
    auto                         exe_ctx{helpers::program(source, {}, tc.triple)};
    const target::target_options exe_target{.triple_str = std::string{tc.triple}};
    const tempfile               exe_file{"test_start_exe"};
    REQUIRE(helpers::emit_executable(*exe_ctx, context, exe_file, exe_target));
    CHECK(path_utils::exists(exe_file));
    CHECK(bin_utils::check_elf_header(exe_file));
}

TEST_CASE("A Linux executable sets the thread pointer before main runs") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    struct arch_case {
        std::string_view triple;
        std::string_view sets_pointer;
    };
    const auto tc{GENERATE(arch_case{"x86_64-unknown-linux-gnu", "syscall"},
                           arch_case{"aarch64-unknown-linux-gnu", "msr tpidr_el0, x0"})};

    constexpr std::string_view source{R"(
        threadlocal let mut counter: u64 = 5;
        pub const main = fn(): i32 {
            counter += 1;
            return @intCast(i32, counter);
        };
    )"};
    auto [ctx, llvm_mod]{lower_for_triple(source, context, tc.triple)};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("thread_local"));

    // `__ghoti_linux_main` calls the setup, which maps the block and sets the pointer
    const auto& entry{UNWRAP(llvm_mod->getFunction("__ghoti_linux_main"))};
    bool        calls_setup{false};
    for (const auto& block : entry) {
        for (const auto& inst : block) {
            if (const auto* call{llvm::dyn_cast<llvm::CallInst>(&inst)};
                call && call->getCalledFunction() &&
                call->getCalledFunction()->getName().contains("init_tls")) {
                calls_setup = true;
            }
        }
    }
    CHECK(calls_setup);
    CHECK(ir.contains(tc.sets_pointer));
}

TEST_CASE("A Windows module with thread-locals leaves its TLS directory to the link") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;
    const auto                triple{GENERATE(std::string_view{"x86_64-pc-windows-msvc"},
                                              std::string_view{"x86_64-w64-windows-gnu"})};

    // A linked C runtime's `tlssup` defines the directory, and a link with none adds ghoti's
    auto [ctx, llvm_mod]{lower_for_triple(R"(
        threadlocal let mut counter: u64 = 5;
        pub const main = fn(): i32 { counter += 1; return @intCast(i32, counter); };
    )",
                                          context,
                                          triple)};
    for (const auto* name : {"_tls_used", "_tls_index", "_tls_start", "_tls_end"}) {
        CAPTURE(name);
        const auto* global{llvm_mod->getNamedGlobal(name)};
        CHECK((global == nullptr || global->isDeclaration()));
    }
}

TEST_CASE("A Linux arch with no freestanding _start is rejected with a diagnostic") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::program(R"(
        pub const main = fn(): i32 {
            return 0;
        };
    )",
                              {},
                              "powerpc64le-unknown-linux-gnu")};

    // powerpc64le's target is built in, but std/start.gh has no `_start` for it
    CHECK(lower_error_for_triple(*ctx, context, "powerpc64le-unknown-linux-gnu") ==
          codegen::error::UNSUPPORTED_TARGET);
    CHECK_FALSE(codegen::can_emit_freestanding_entry(
        target::resolve_target_triple("powerpc64le-unknown-linux-gnu")));
    CHECK(codegen::can_emit_freestanding_entry(
        target::resolve_target_triple("riscv64-unknown-linux-gnu")));
}

TEST_CASE("Non-Linux targets keep the crt-provided entry and get no _start") {
    const codegen::llvm_scope  scope;
    llvm::LLVMContext          context;
    constexpr std::string_view source{R"(
        pub const main = fn(): i32 {
            return 0;
        };
    )"};

    SECTION("Windows MinGW") {
        auto [ctx, llvm_mod]{lower_for_triple(source, context, "x86_64-w64-windows-gnu")};
        CHECK_FALSE(llvm_mod->getFunction("_start"));
        CHECK(llvm_mod->getFunction("main"));
        // MinGW's codegen calls `__main` from `main`
        CHECK(llvm_mod->getFunction("__main"));
    }

    SECTION("macOS") {
        auto [ctx, llvm_mod]{lower_for_triple(source, context, "x86_64-apple-macosx")};
        CHECK_FALSE(llvm_mod->getFunction("_start"));
        CHECK(llvm_mod->getFunction("main"));
    }
}

TEST_CASE("main gets every argument, however many and however quoted") {
    const codegen::llvm_scope scope;
    // 1 for each argument, plus 100 if the last two arrive intact
    auto ctx{helpers::checked_program(R"(
        const eq = fn(a: [:0]u8, b: []u8): bool {
            if (a.len != b.len) { return false; }
            for (0..a.len) |i| {
                if (a[i] != b[i]) { return false; }
            }
            return true;
        };
        pub const main = fn(args: [][:0]u8): i32 {
            let n = args.len;
            let intact = eq(args[n - 2], "two words") and eq(args[n - 1], "quote\"d");
            return @intCast(i32, n) + if (intact) 100 else 0;
        };
    )",
                                      {},
                                      stdx::none,
                                      false)};

    llvm::LLVMContext context;
    const auto extension{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE)};
    const tempfile exe{
        std::in_place,
        fmt::format("{}{}", tempfile::make_temp_path("test_many_args").string(), extension)};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path));

    // More than the 16 (Windows) or 128 (POSIX) arguments the entry once had room for
    std::vector<std::string> argv{exe.path.string()};
    for (usize i{0}; i < 140; ++i) { argv.emplace_back(fmt::format("arg{}", i)); }
    argv.emplace_back("two words");
    argv.emplace_back("quote\"d");
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{argv}))) == 143 + 100);
}

TEST_CASE("@export as 'main' picks the entry point") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        const my_main = fn(): i32 {
            return 42;
        };
        @export(my_main, .{ .name = "main" });
    )")};
    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context))};

    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod, &os));

    const auto& ghoti_main_fn{UNWRAP(llvm_mod->getFunction("_ghoti_main"))};
    CHECK(ghoti_main_fn.getReturnType()->isIntegerTy(32));
    CHECK(ghoti_main_fn.arg_size() == 0);
    // Linux enters at `start.gh`'s `_start`, which calls the picked function
    CHECK(llvm_mod->getFunction(codegen::entry_symbol_of(stdx::none)));
}

TEST_CASE("std/start.gh analyzes on its own") {
    mod::file_loader loader;
    const auto       path{UNWRAP(mod::find_start())};
    const auto       run{helpers::analyze_files(loader, path)};
    CHECK(run->out->succeeded());
    CHECK(UNWRAP(run->modules->try_get_file_module(path))->is_start);
}

TEST_CASE("The entry code's @compileError is reported at the program's main") {
    const tempdir dir{"entry_errors"};
    dir.write("start.gh", R"(const run = fn(): i32 {
    if comptime (@typeInfo(@TypeOf(@entryMain())).function.params.len == 0) {
        @compileError("main must take its arguments");
    }
    return 0;
};
)");
    dir.write("main.gh", "\n\npub const main = fn(): void {};\n");
    set_env("GHOTI_START", (dir.path / "start.gh").string());
    const auto restore{gsl::finally([] { set_env("GHOTI_START", ""); })};

    mod::file_loader loader;
    const auto       run{helpers::analyze_files(loader, dir.path / "main.gh", {.entry = true})};

    const auto& diags{run->out->diagnostics};
    REQUIRE(diags.size() == 1);
    const auto& diag{diags[0]};
    CHECK(diag.get_error() == sema::error::COMPILE_ERROR_REACHED);
    CHECK(UNWRAP(diag.location()).line == 2);
    const auto message{UNWRAP(diag.get_message())};
    CHECK(message.starts_with("main must take its arguments (required by "));
    CHECK(message.ends_with("start.gh:3:22)"));
}

} // namespace ghoti::tests
