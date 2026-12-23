#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <fmt/format.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/Casting.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/enum.hh>
#include <stdx/harness/hooks.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "codegen/foreign_input.hh"
#include "codegen/linker.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "ghoti/config.h"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"
#include "target/triple.hh"
#include "translate_c/reader.hh"

namespace ghoti::tests {

TEST_CASE("In-process LLD execution for main entry point across targets and optimization levels") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // No `args` param, so this links even without a real sysroot for the target.
    constexpr auto input = R"(
        pub const main = fn(): i32 {
            return 0;
        };
    )";

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "aarch64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "x86_64-apple-darwin",
                                   "arm64-apple-darwin",
                                   "wasm32-unknown-unknown")};
    const auto level{GENERATE(from_range(stdx::enum_range<target::opt_level>()))};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};

    const tempfile               out_file{"test_e2e_exe"};
    const target::target_options target_opts{
        .triple_str = std::string{triple_str},
        .level      = level,
    };
    const codegen::optimizer_options opt_opts{
        .level = level,
    };

    CHECK(helpers::emit_executable(*ctx, context, out_file, target_opts, opt_opts));
    CHECK(path_utils::exists(out_file));
    CHECK(std::filesystem::file_size(out_file) > 0);
}

TEST_CASE("extern targets are forwarded to the real linker invocation") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        extern("ghoti_test_missing_lib_9f3a") const foo: fn(): void;
        pub const main = fn(): i32 {
            foo();
            return 0;
        };
    )";

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc")};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};

    const tempfile               out_file{"test_extern_lib_link"};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    // Windows writes the missing import library itself; elsewhere the linker names it
    const auto result{helpers::emit_executable(*ctx, context, out_file, target_opts)};
    if (target::resolve_target_triple(triple_str).isOSWindows()) {
        CHECK(result);
    } else {
        const auto& diag{UNWRAP_ERR(result)};
        REQUIRE(diag.get_message());
        CHECK(diag.get_message()->contains("ghoti_test_missing_lib_9f3a"));
    }
}

TEST_CASE("macOS targets link against libSystem from any host") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        extern("System", "write") const sys_write: fn(fd: i32, buf: ^u8, count: usize): isize;
        pub const main = fn(): i32 {
            let msg = "hi";
            return @intCast(i32, sys_write(1, msg.ptr, msg.len));
        };
    )";

    const auto triple_str{
        GENERATE(as<std::string_view>{}, "x86_64-apple-macos", "arm64-apple-macos")};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};

    const tempfile               out_file{"test_macos_libsystem_link"};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    CHECK(helpers::emit_executable(*ctx, context, out_file, target_opts));
    CHECK(std::filesystem::file_size(out_file) > 0);
}

TEST_CASE("a builtins archive fills symbols that nothing else defines") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // A C symbol names no library, so only the archive can satisfy it
    constexpr auto user     = R"(
        extern("c", "ghoti_builtins_probe") const probe: fn(): i32;
        pub const main = fn(): i32 {
            return probe();
        };
    )";
    constexpr auto builtins = R"(
        export("ghoti_builtins_probe") const probe = fn(): i32 { return 0; };
    )";

    llvm::LLVMContext context;
    const tempfile    archive{"test_builtins.a"};
    {
        auto ctx{helpers::checked_program(builtins)};
        REQUIRE(helpers::emit_static_lib(*ctx, context, archive));
    }

    const tempfile out_file{"test_builtins_exe"};
    auto           linker_opts{helpers::default_linker_options()};
    {
        auto ctx{helpers::checked_program(user)};
        CHECK_FALSE(helpers::emit_executable(*ctx, context, out_file, {}, {}, linker_opts));
    }
    linker_opts.builtins = archive.path;
    {
        auto ctx{helpers::checked_program(user)};
        CHECK(helpers::emit_executable(*ctx, context, out_file, {}, {}, linker_opts));
    }
    CHECK(std::filesystem::file_size(out_file) > 0);
}

TEST_CASE("a builtins archive wins over the platform library's copy of a routine") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto user     = R"(
        extern("c", "abs") const c_abs: fn(x: c_int): c_int;
        pub const main = fn(): i32 {
            return c_abs(-1);
        };
    )";
    constexpr auto builtins = R"(
        const abs = fn(x: c_int) callconv(.c): c_int {
            _ = x;
            return 42;
        };
        @export(abs, .{ .name = "abs", .linkage = .weak, .visibility = .hidden });
    )";

    llvm::LLVMContext context;
    const tempfile    archive{"test_builtins_precedence.a"};
    {
        auto ctx{helpers::checked_program(builtins)};
        REQUIRE(helpers::emit_static_lib(*ctx, context, archive));
    }

    const auto extension{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE)};
    const tempfile exe{std::in_place,
                       fmt::format("{}{}",
                                   tempfile::make_temp_path("test_builtins_precedence").string(),
                                   extension)};
    auto           linker_opts{helpers::default_linker_options()};
    linker_opts.builtins = archive.path;
    auto ctx{helpers::checked_program(user)};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, {}, {}, linker_opts));
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 42);
}

TEST_CASE("an executable starts at an entry its inputs define") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-apple-macos",
                                   "x86_64-pc-windows-msvc")};

    // An object built on its own has none of ghoti's entry code
    llvm::LLVMContext            context;
    auto                         ctx{helpers::checked_program(R"(
        export("ghoti_named_entry") const go = fn(): void {};
    )")};
    const tempfile               object{"test_entry_object.o"};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};
    REQUIRE(helpers::emit_object(*ctx, context, object, target_opts));
    const tempfile out_file{"test_entry_exe"};

    SECTION("ghoti's own entry, which nothing defines") {
        const auto& diag{UNWRAP_ERR(codegen::link_executable(object, out_file, target_opts))};
        REQUIRE(diag.get_message());
        CHECK(diag.get_message()->contains(
            fmt::format("none of the inputs defines '{}'", codegen::entry_symbol_of(triple_str))));
    }

    SECTION("an entry the options name") {
        CHECK(codegen::link_executable(
            object, out_file, target_opts, {.entry = std::string{"ghoti_named_entry"}}));
    }
}

TEST_CASE("windows entry point argv link failure includes sysroot hint") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        pub const main = fn(args: [][:0]u8): i32 {
            return @intCast(i32, args.len);
        };
    )";

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};

    const tempfile               out_file{"test_windows_argv_link"};
    const target::target_options target_opts{.triple_str = "x86_64-w64-windows-gnu"};

    const auto result{helpers::emit_executable(*ctx, context, out_file, target_opts)};
    if (!result) {
        const auto& diag{result.error()};
#if GHOTI_WINDOWS
        CHECK(UNWRAP(diag.get_message()).contains("hint: set GHOTI_WIN_SYSROOT_LIB"));
#else
        CHECK(UNWRAP(diag.get_message()).contains("error: unable to find library"));
#endif
    }
}

TEST_CASE("A Windows import library that can't be found is written from what the program uses") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // No SDK ships `kernelbase.lib`, so every host links this through a written import library
    constexpr auto input = R"(
        extern("kernelbase", "GetTickCount") const ticks: extern fn() callconv(.winapi): u32;
        pub const main = fn(): i32 {
            let a = ticks();
            return if (ticks() >= a) 7 else 1;
        };
    )";

    // 32-bit x86 links against the stdcall-decorated `_GetTickCount@0`
    const auto triple{GENERATE(as<std::string_view>{},
                               "x86_64-pc-windows-msvc",
                               "x86_64-w64-windows-gnu",
                               "i686-pc-windows-msvc",
                               "i686-w64-windows-gnu")};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input, {}, stdx::none, false)};
    const tempfile    exe{
        std::in_place,
        fmt::format("{}.exe", tempfile::make_temp_path("test_written_implib").string())};
    const target::target_options target_opts{.triple_str = std::string{triple}};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, target_opts));
#if GHOTI_WINDOWS
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 7);
#endif
}

TEST_CASE(
    "Thread-locals keep their values and alignment on every Windows target with no C runtime") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // The link supplies the TLS directory, which an executable's accesses never name
    constexpr auto input = R"(
        threadlocal let mut counter: u64 = 41;
        @[align(64)] threadlocal let mut aligned: u8 = 9;
        pub const main = fn(): i32 {
            counter += 1;
            if (@intFromPtr(^aligned) % 64 != 0) return 1;
            return @intCast(i32, counter) + aligned;
        };
    )";
    const auto     triple{GENERATE(as<std::string_view>{},
                                   "x86_64-pc-windows-msvc",
                                   "x86_64-w64-windows-gnu",
                                   "i686-pc-windows-msvc",
                                   "i686-w64-windows-gnu")};
    CAPTURE(triple);

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input, {}, triple, false)};
    const tempfile    exe{
        std::in_place,
        fmt::format("{}.exe", tempfile::make_temp_path("test_windows_tls").string())};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, {.triple_str = std::string{triple}}));
#if GHOTI_WINDOWS
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 51);
#endif
}

TEST_CASE("Objects and static libraries with thread-locals carry their own Windows TLS directory") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // Another linker may take these with no C runtime, so they bring what the link would add
    constexpr auto input = R"(
        threadlocal let mut counter: u64 = 41;
        pub const main = fn(): i32 {
            counter += 1;
            return @intCast(i32, counter);
        };
    )";
    const auto     triple_str{GENERATE(as<std::string_view>{},
                                       "x86_64-pc-windows-msvc",
                                       "x86_64-w64-windows-gnu",
                                       "i686-pc-windows-msvc",
                                       "i686-w64-windows-gnu")};
    CAPTURE(triple_str);
    const llvm::Triple           triple{std::string{triple_str}};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    llvm::LLVMContext context;
    const tempfile    object{"test_tls_object.o"};
    const tempfile    archive{"test_tls_library.a"};
    const tempfile    plain{"test_tls_plain.o"};
    {
        auto ctx{helpers::checked_program(input, {}, triple_str, false)};
        REQUIRE(helpers::emit_object(*ctx, context, object, target_opts));
    }
    {
        auto ctx{helpers::checked_program(input, {}, triple_str, false)};
        REQUIRE(helpers::emit_static_lib(*ctx, context, archive, target_opts));
    }
    {
        auto ctx{helpers::checked_program(
            "pub const main = fn(): i32 { return 0; };", {}, triple_str, false)};
        REQUIRE(helpers::emit_object(*ctx, context, plain, target_opts));
    }
    const std::vector<std::filesystem::path> objects{object.path};
    const std::vector<std::filesystem::path> archives{archive.path};
    const std::vector<std::filesystem::path> plains{plain.path};
    CHECK(UNWRAP(codegen::defines_symbol(objects, triple, "_tls_used")));
    CHECK(UNWRAP(codegen::defines_symbol(archives, triple, "_tls_used")));
    CHECK_FALSE(UNWRAP(codegen::defines_symbol(plains, triple, "_tls_used")));

    // Ghoti's own link of it adds a copy too, and the two are one
    const tempfile exe{
        std::in_place,
        fmt::format("{}.exe", tempfile::make_temp_path("test_tls_object_exe").string())};
    REQUIRE(codegen::link_executable(object, exe.path, target_opts));
#if GHOTI_WINDOWS
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 42);
#endif
}

TEST_CASE("A stripped executable keeps no symbol table and still links for every target") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        const twice = fn(x: i32): i32 { return x * 2; };
        pub const main = fn(): i32 { return twice(0); };
    )";

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "arm64-apple-darwin",
                                   "wasm32-unknown-unknown")};
    CAPTURE(triple_str);
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    const auto size_of{[&](bool strip) {
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(input)};
        const tempfile    out_file{"test_strip_exe"};
        auto              linker_opts{helpers::default_linker_options()};
        linker_opts.strip = strip;
        REQUIRE(helpers::emit_executable(*ctx, context, out_file, target_opts, {}, linker_opts));
        return std::filesystem::file_size(out_file);
    }};

    // A PE image linked for MSVC has no symbol table to begin with
    const llvm::Triple triple{std::string{triple_str}};
    if (triple.isWindowsMSVCEnvironment()) {
        CHECK(size_of(true) == size_of(false));
    } else {
        CHECK(size_of(true) < size_of(false));
    }
}

namespace {

// The stack an image asks its loader for, or for wasm where its stack pointer starts
[[nodiscard]] auto stack_size_of(const std::filesystem::path& image) -> stdx::option<u64> {
    auto binary{llvm::object::createBinary(image.string())};
    REQUIRE(binary);
    const auto* object{binary->getBinary()};
    if (const auto* coff{llvm::dyn_cast<llvm::object::COFFObjectFile>(object)}) {
        if (const auto* pe{coff->getPE32PlusHeader()}) { return pe->SizeOfStackReserve; }
        return coff->getPE32Header()->SizeOfStackReserve;
    }
    if (const auto* elf{llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(object)}) {
        auto headers{elf->getELFFile().program_headers()};
        REQUIRE(headers);
        for (const auto& header : *headers) {
            if (header.p_type == llvm::ELF::PT_GNU_STACK) { return header.p_memsz; }
        }
        return stdx::none;
    }
    if (const auto* macho{llvm::dyn_cast<llvm::object::MachOObjectFile>(object)}) {
        for (const auto& command : macho->load_commands()) {
            if (command.C.cmd == llvm::MachO::LC_MAIN) {
                return macho->getEntryPointCommand(command).stacksize;
            }
        }
    }
    // The stack sits above the data and grows down from the top, where `__stack_pointer` starts
    if (const auto* wasm{llvm::dyn_cast<llvm::object::WasmObjectFile>(object)}) {
        for (const auto& global : wasm->globals()) {
            const auto& init{global.InitExpr.Inst};
            if (global.Type.Mutable && init.Opcode == llvm::wasm::WASM_OPCODE_I32_CONST) {
                return static_cast<u64>(init.Value.Int32);
            }
        }
    }
    return stdx::none;
}

} // namespace

TEST_CASE("An executable's stack is 16 MiB, 1 MiB on wasm, unless the options ask otherwise") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        pub const main = fn(): i32 { return 0; };
    )";

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "i686-pc-windows-msvc",
                                   "arm64-apple-darwin",
                                   "wasm32-unknown-unknown")};
    CAPTURE(triple_str);
    const llvm::Triple           triple{std::string{triple_str}};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};
    const auto                   stack_of{[&](stdx::option<u64> asked) {
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(input)};
        const tempfile    out_file{"test_stack_size_exe"};
        auto              linker_opts{helpers::default_linker_options()};
        linker_opts.stack_size = asked;
        REQUIRE(helpers::emit_executable(*ctx, context, out_file, target_opts, {}, linker_opts));
        return stack_size_of(out_file);
    }};

    // A wasm stack pointer starts its stack's size above the data, which stays put
    if (triple.isWasm()) {
        const auto base{UNWRAP(stack_of(codegen::WASM_STACK_SIZE))};
        CHECK(stack_of(stdx::none) == stdx::option<u64>{base});
        CHECK(stack_of(codegen::WASM_STACK_SIZE * 3) ==
              stdx::option<u64>{base + (codegen::WASM_STACK_SIZE * 2)});
        return;
    }
    const auto asked{u64{48} << 20U};
    CHECK(stack_of(asked) == stdx::option<u64>{asked});
    CHECK(stack_of(stdx::none) == stdx::option<u64>{codegen::DEFAULT_STACK_SIZE});
}

TEST_CASE("An executable built for link-time optimization links for every target") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        const twice = fn(x: i32): i32 { return x * 2; };
        pub const main = fn(): i32 { return twice(0); };
    )";

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "aarch64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "arm64-apple-darwin",
                                   "wasm32-unknown-unknown")};
    CAPTURE(triple_str);
    const target::target_options     target_opts{.triple_str = std::string{triple_str},
                                                 .level      = target::opt_level::O2};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O2, .lto = true};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};
    const tempfile    out_file{"test_lto_exe"};
    const auto built{helpers::emit_executable(*ctx, context, out_file, target_opts, opt_opts)};
    INFO((built ? std::string{} : built.error().get_message().value_or(std::string{})));
    REQUIRE(built);
    CHECK(std::filesystem::file_size(out_file) > 0);
}

TEST_CASE("A wasm image links for link-time optimization after another wasm link") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        pub const main = fn(): i32 { return 0; };
    )";

    // wasm-ld once refused any LTO link after its first link in a process
    const target::target_options target_opts{.triple_str = "wasm32-unknown-unknown",
                                             .level      = target::opt_level::O2};
    for (const bool lto : {false, true, true}) {
        CAPTURE(lto);
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(input)};
        const tempfile    out_file{"test_wasm_relink"};
        const auto        built{helpers::emit_executable(
            *ctx, context, out_file, target_opts, {.level = target::opt_level::O2, .lto = lto})};
        INFO((built ? std::string{} : built.error().get_message().value_or(std::string{})));
        CHECK(built);
    }
}

TEST_CASE("An executable built for link-time optimization runs, calling into compiler_rt") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // A 128-bit division the linker's codegen turns into a builtin call, after the scan for them
    constexpr auto input = R"(
        const divide = fn(a: u128, b: u128): u128 { return a / b; };
        pub const main = fn(args: [][:0]u8): i32 {
            let wide: u128 = @intCast(u128, args.len) * 1000000000000000000000000;
            return 41 + @intCast(i32, divide(wide, wide));
        };
    )";

    const target::target_options     target_opts{.level = target::opt_level::O2};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O2, .lto = true};
    llvm::LLVMContext                context;
    auto                             ctx{helpers::checked_program(input)};
    const tempfile exe{std::in_place,
                       fmt::format("{}.exe", tempfile::make_temp_path("test_lto_run").string())};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, target_opts, opt_opts));
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 42);
}

TEST_CASE("Under link-time optimization a C function the program calls is inlined into it") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        extern const add: extern fn(a: c_int, b: c_int): c_int;
        pub const main = fn(): i32 { return add(40, 2); };
    )";
    tempdir        dir{"test_lto_c"};
    dir.write("add.c", "int add(int a, int b) { return a + b; }\n");

    // An ELF image keeps a symbol table to look in, whichever machine builds it
    constexpr std::string_view   ELF{"x86_64-unknown-linux-gnu"};
    const target::target_options target_opts{.triple_str = std::string{ELF},
                                             .level      = target::opt_level::O2};
    const auto                   links_add{[&](bool lto) {
        const auto                      c_object{dir.path / (lto ? "add.bc" : "add.o")};
        const translate_c::read_options c_source{.header               = dir.path / "add.c",
                                                 .triple               = std::string{ELF},
                                                 .host_system_includes = false};
        REQUIRE_FALSE(
            translate_c::compile(c_source, c_object, {.level = "2", .bitcode = lto}).failed);

        llvm::LLVMContext                  context;
        auto                               ctx{helpers::checked_program(input, {}, ELF, false)};
        const tempfile                     exe{"test_lto_c_exe"};
        std::vector<std::filesystem::path> objects{c_object};
        auto                               linker_opts{helpers::default_linker_options()};
        linker_opts.objects = objects;
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2, .lto = lto};
        const auto                       built{
            helpers::emit_executable(*ctx, context, exe, target_opts, opt_opts, linker_opts)};
        INFO((built ? std::string{} : built.error().get_message().value_or(std::string{})));
        REQUIRE(built);

        const std::vector<std::filesystem::path> image{exe.path};
        return UNWRAP(codegen::defines_symbol(image, llvm::Triple{std::string{ELF}}, "add"));
    }};
    CHECK(links_add(false));
    CHECK_FALSE(links_add(true));
}

TEST_CASE("Bitcode is read for the symbols and thread-locals a link looks for") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    constexpr auto input = R"(
        extern("c", "calloc") const calloc: fn(n: usize, size: usize): ^mut u8;
        threadlocal let mut counter: u64 = 41;
        export("scan_entry") const entry = fn(): i32 { return 0; };
        pub const main = fn(): i32 {
            counter += 1;
            _ = calloc(1uz, 4uz);
            return @intCast(i32, counter);
        };
    )";
    const auto     triple_str{
        GENERATE(as<std::string_view>{}, "x86_64-pc-windows-msvc", "x86_64-unknown-linux-gnu")};
    CAPTURE(triple_str);
    const llvm::Triple           triple{std::string{triple_str}};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input, {}, triple_str, false)};
    auto              mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context))};
    const auto        machine{UNWRAP(codegen::create_target_machine(target_opts))};
    const tempfile    bitcode{"test_lto_scan.bc"};
    REQUIRE(codegen::emit_lto_bitcode_file(*mod, *machine, bitcode.path));

    const std::vector<std::filesystem::path> inputs{bitcode.path};
    CHECK(UNWRAP(codegen::defines_symbol(inputs, triple, "scan_entry")));
    CHECK_FALSE(UNWRAP(codegen::defines_symbol(inputs, triple, "calloc")));
    CHECK(codegen::uses_thread_locals(inputs));
    CHECK(std::ranges::contains(codegen::undefined_symbols(bitcode.path), "calloc"));

    // The linker compiles each function for the build's machine, calling no C library it adds
    const auto& entry_fn{UNWRAP(mod->getFunction("scan_entry"))};
    CHECK(entry_fn.hasFnAttribute("target-cpu"));
    CHECK(entry_fn.hasFnAttribute("no-builtins"));
}

TEST_CASE("An executable emitted as several code units runs like one emitted whole") {
    const codegen::llvm_scope scope;

    // A variable every unit writes, a constant more than one reads, and calls across them
    constexpr auto input = R"(
        let mut counter: i32 = 0;
        const table: [4]i32 = .{ 1, 2, 3, 4 };
        const bump = fn(by: i32): void { counter += by; };
        const pick = fn(i: usize): i32 { return table[i]; };
        const twice = fn(x: i32): i32 { return x * 2; };
        const last = fn(): i32 { return table[3] + pick(0); };
        const total = fn(): i32 {
            bump(pick(1));
            bump(twice(pick(3)));
            bump(last());
            return counter;
        };
        pub const main = fn(): i32 { return total(); };
    )";

    const auto units{GENERATE(u32{1}, u32{2}, u32{5})};
    const auto level{GENERATE(target::opt_level::O0, target::opt_level::O2)};

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};
    const auto extension{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE)};
    const tempfile exe{
        std::in_place,
        fmt::format("{}{}", tempfile::make_temp_path("code_units").string(), extension)};

    const target::target_options     target_opts{.level = level};
    const codegen::optimizer_options opt_opts{.level = level, .codegen_units = units};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, target_opts, opt_opts));
    CHECK(spawn_child(mock_argv{exe.path.string()}).transform(helpers::portable_exit_code) == 15U);

    // No unit's object outlives the link
    auto unit_object{exe.path};
    unit_object.replace_extension(".1.o");
    CHECK_FALSE(path_utils::exists(unit_object));
}

TEST_CASE("An error emitting one code unit is the build's error") {
    const codegen::llvm_scope        scope;
    llvm::LLVMContext                context;
    auto                             ctx{helpers::checked_program(R"(
        const fine = fn(x: i32): i32 { return x + 1; };
        const broken = fn(): void {
            asm { template: "definitely_not_an_instruction", options: (volatile) };
        };
        pub const main = fn(): i32 {
            broken();
            return fine(1);
        };
    )")};
    const tempfile                   exe{"code_units_error"};
    const codegen::optimizer_options opt_opts{.codegen_units = 3};
    const auto emitted{helpers::emit_executable(*ctx, context, exe.path, {}, opt_opts)};
    REQUIRE_FALSE(emitted);
    // x86 calls it an "invalid" mnemonic and AArch64 an "unrecognized" one
    CHECK(emitted.error().get_message().value_or("").contains("instruction mnemonic"));
}

} // namespace ghoti::tests
