#include "codegen/linker.hh"
#include "target/options.hh"
#include "target/triple.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <llvm/Object/Binary.h>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <gsl/span>
#include <lld/Common/CommonLinkerContext.h>
#include <lld/Common/Driver.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Object/COFFImportFile.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/LLVMDriver.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/WindowsDriver/MSVCPaths.h>
#include <stdx/fixed/hash_table.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "codegen/c_library.hh"
#include "codegen/elf_dynamic.hh"
#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/opt_level.hh"
#include "codegen/runtime_libcalls.hh"
#include "codegen/target.hh"
#include "codegen/windows_tls.hh"
#include "module/stdlib.hh"
#include "support/env.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"

LLD_HAS_DRIVER(macho)
LLD_HAS_DRIVER(coff)
LLD_HAS_DRIVER(mingw)
LLD_HAS_DRIVER(elf)
LLD_HAS_DRIVER(wasm)

// Clears the flag wasm-ld leaves set after a link, in `third-party/llvm/shims/lld_wasm_relink.cpp`
extern "C" void ghoti_lld_wasm_allow_lto();

// LLVM's `dsymutil`, built as a library
auto dsymutil_main(int argc, char** argv, const llvm::ToolContext& context) -> int;

namespace ghoti::codegen {

namespace {

constexpr auto exe_permissions{
    std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
    std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
    std::filesystem::perms::others_exec};

// A real SDK is used as the link sysroot
struct darwin_sdk {
    std::string path;
    bool        bundled{false};
};

// `SDKROOT` isn't set in every environment that has a usable macOS SDK, fall back to xcrun and
// then to the shipped stubs so cross links work from any host
[[nodiscard]] auto resolve_darwin_sdk() -> stdx::option<darwin_sdk> {
    if (const auto sdkroot{get_env("SDKROOT")}) { return darwin_sdk{std::string{*sdkroot}}; }

    static const auto cached_sdk{[] -> stdx::option<darwin_sdk> {
        piped_process proc{mock_argv{"xcrun", "-sdk", "macosx", "--show-sdk-path"}};
        const auto    exit_code{proc.close_stdin_and_wait()};
        if (exit_code && *exit_code == 0) {
            std::string path;
            std::getline(proc.stdout_stream(), path);
            string_utils::strip_trailing_cr(path);
            if (!path.empty()) { return darwin_sdk{path}; }
        }

        if (const auto bundled{mod::find_lib_path("libc/darwin")}) {
            return darwin_sdk{bundled->string(), true};
        }
        return stdx::none;
    }()};
    return cached_sdk;
}

// The SDK version recorded in `SDKSettings.json`, which the linker stamps into the image
[[nodiscard]] auto read_darwin_sdk_version(const std::string& sdk_path)
    -> stdx::option<std::string> {
    auto buffer{llvm::MemoryBuffer::getFile(
        (std::filesystem::path{sdk_path} / "SDKSettings.json").string())};
    if (!buffer) { return stdx::none; }

    auto parsed{llvm::json::parse((*buffer)->getBuffer())};
    if (!parsed) { return stdx::none; }
    const auto* settings{parsed->getAsObject()};
    if (!settings) { return stdx::none; }
    for (const auto* key : {"Version", "MinimalDisplayName"}) {
        if (const auto version{settings->getString(key)}) { return version->str(); }
    }
    return stdx::none;
}

// Extra objects, then one `<dir_flag><dir>` per library search path
auto add_extra_inputs(std::vector<std::string>&   args,
                      const extra_linker_options& linker_opts,
                      std::string_view            dir_flag) -> void {
    for (const auto& obj : linker_opts.objects) { args.emplace_back(obj.string()); }
    for (const auto& dir : linker_opts.library_paths) {
        args.emplace_back(fmt::format("{}{}", dir_flag, dir.string()));
    }
}

// After the user's inputs so they get first claim on a symbol, but before the platform's own
// libraries
auto add_builtins(std::vector<std::string>& args, const extra_linker_options& linker_opts) -> void {
    if (linker_opts.builtins) { args.emplace_back(linker_opts.builtins->string()); }
}

auto add_unix_libraries(std::vector<std::string>& args, const extra_linker_options& linker_opts)
    -> void {
    for (const auto& lib : linker_opts.libraries) { args.emplace_back(fmt::format("-l{}", lib)); }
}

// Where a Windows program starts when no C runtime is linked
constexpr std::string_view GHOTI_WINDOWS_ENTRY{"__ghoti_windows_start"};

// The symbol an executable starts at, which ghoti's entry code defines unless the options name one
[[nodiscard]] auto entry_point(const llvm::Triple& triple, const extra_linker_options& linker_opts)
    -> std::string {
    if (linker_opts.entry) { return *linker_opts.entry; }
    if (triple.isOSWindows()) { return std::string{GHOTI_WINDOWS_ENTRY}; }
    // Linux enters at `std/start.gh`'s freestanding `_start` (no crt/libc)
    return triple.isOSLinux() ? "_start" : "main";
}

// How far an executable's stack may grow: as asked, else the default for the target
[[nodiscard]] auto stack_size_of(const llvm::Triple&         triple,
                                 const extra_linker_options& linker_opts) -> u64 {
    if (linker_opts.stack_size) { return *linker_opts.stack_size; }
    return triple.isWasm() ? WASM_STACK_SIZE : DEFAULT_STACK_SIZE;
}

auto add_darwin_args(std::vector<std::string>&   args,
                     const llvm::Triple&         triple,
                     const std::string&          obj_path_str,
                     const std::string&          out_path_str,
                     const extra_linker_options& linker_opts,
                     bool                        is_dylib) -> void {
    args.emplace_back("ld64.lld");
    if (is_dylib) { args.emplace_back("-dylib"); }
    args.emplace_back("-arch");
    const std::string arch_name{
        triple.getArch() == llvm::Triple::aarch64 ? "arm64" : std::string{triple.getArchName()}};
    args.emplace_back(arch_name);
    args.emplace_back("-platform_version");
    args.emplace_back("macos");

    std::string min_version;
    const auto  os_ver{triple.getOSVersion()};
    if (os_ver.getMajor() != 0) {
        min_version = os_ver.getAsString();
    } else if (const auto env_ver{get_env("MACOSX_DEPLOYMENT_TARGET")}) {
        min_version = *env_ver;
    } else if (triple.getArch() == llvm::Triple::aarch64) {
        min_version = "11.0.0";
    } else {
        min_version = "10.15.0";
    }

    const auto sdk{resolve_darwin_sdk()};
    auto       sdk_version{min_version};
    if (sdk) {
        if (auto version{read_darwin_sdk_version(sdk->path)}) { sdk_version = std::move(*version); }
    }
    args.emplace_back(min_version);
    args.emplace_back(sdk_version);
    args.emplace_back(obj_path_str);

    add_extra_inputs(args, linker_opts, "-L");

    args.emplace_back("-o");
    args.emplace_back(out_path_str);
    // ld64 starts at `_main` by default, and takes another entry as Mach-O spells the symbol
    if (!is_dylib && linker_opts.entry) {
        args.emplace_back("-e");
        args.emplace_back(fmt::format("_{}", *linker_opts.entry));
    }
    // `LC_MAIN` records the main thread's stack in whole pages, as hex without a `0x`
    if (!is_dylib) {
        args.emplace_back("-stack_size");
        args.emplace_back(
            fmt::format("{:x}", llvm::alignTo(stack_size_of(triple, linker_opts), 16'384)));
    }

    args.emplace_back("-dead_strip");
    // Local symbols and debug notes go, where what a dylib exports has to stay
    if (linker_opts.strip) { args.insert(args.end(), {"-x", "-S"}); }
    if (sdk && sdk->bundled) {
        args.emplace_back(fmt::format("-L{}", sdk->path));
    } else if (sdk) {
        args.emplace_back("-syslibroot");
        args.emplace_back(sdk->path);
    }
    add_unix_libraries(args, linker_opts);
    add_builtins(args, linker_opts);
    if (sdk) { args.emplace_back("-lSystem"); }
}

// Directories that may hold the Win32 import libraries (`kernel32.lib`, `shell32.lib`, ...).
// Populated from, in order: the `GHOTI_WIN_SYSROOT_LIB` override, the `LIB` environment
// variable, and an auto-detected Windows SDK.
[[nodiscard]] auto windows_import_lib_dirs(const llvm::Triple& triple) -> std::vector<std::string> {
    std::vector<std::string> dirs;
    const auto               add_dir{[&](std::string dir) {
        if (dir.empty()) { return; }
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) { return; }
        if (!std::ranges::contains(dirs, dir)) { dirs.emplace_back(std::move(dir)); }
    }};

    const auto add_path_list{[&](std::string_view list) {
        for (usize start{0}; start <= list.size();) {
            const auto sep{list.find(';', start)};
            const auto end{sep == std::string_view::npos ? list.size() : sep};
            if (end > start) {
                add_dir(std::string{stdx::string::substr(list, start, end - start)});
            }
            if (sep == std::string_view::npos) { break; }
            start = sep + 1;
        }
    }};

    if (const auto sysroot{get_env("GHOTI_WIN_SYSROOT_LIB")}) { add_path_list(*sysroot); }
    if (const auto lib_env{get_env("LIB")}) { add_path_list(*lib_env); }

    using sdk_path = std::pair<llvm::SmallString<128>, i32>;
    static const auto sdk{[] -> stdx::option<sdk_path> {
        const auto  vfs{llvm::vfs::getRealFileSystem()};
        std::string path, include_version, lib_version;
        i32         major{0};
        if (!llvm::getWindowsSDKDir(*vfs,
                                    stdx::none,
                                    stdx::none,
                                    stdx::none,
                                    path,
                                    major,
                                    include_version,
                                    lib_version)) {
            return stdx::none;
        }
        llvm::SmallString<128> base{path};
        llvm::sys::path::append(base, "Lib");
        if (major >= 8 && !lib_version.empty()) { llvm::sys::path::append(base, lib_version); }
        return sdk_path{base, major};
    }()};

    if (sdk) {
        auto um_path{sdk->first};
        llvm::sys::path::append(um_path, "um");
        std::string arch_path;
        if (llvm::appendArchToWindowsSDKLibPath(
                sdk->second, um_path, triple.getArch(), arch_path)) {
            add_dir(std::move(arch_path));
        }
    }
    return dirs;
}

// `name` as 32-bit x86 decorates a C symbol, which `-e`, `-u` and `/include:` are handed
[[nodiscard]] auto c_symbol(const llvm::Triple& triple, std::string_view name) -> std::string {
    return triple.getArch() == llvm::Triple::x86 ? fmt::format("_{}", name) : std::string{name};
}

// MinGW GCC/Clang environment on Windows
auto add_mingw_args(std::vector<std::string>&          args,
                    const llvm::Triple&                triple,
                    const std::string&                 obj_path_str,
                    const std::string&                 out_path_str,
                    const extra_linker_options&        linker_opts,
                    const stdx::option<mingw_runtime>& runtime,
                    bool                               is_dylib) -> void {
    args.emplace_back("lld");
    if (is_dylib) { args.emplace_back("-shared"); }
    const std::string emulation{
        triple.getArch() == llvm::Triple::x86_64
            ? "i386pep"
            : (triple.getArch() == llvm::Triple::x86 ? "i386pe" : "arm64pe")};
    args.emplace_back("-m");
    args.emplace_back(emulation);
    // The runtime's startup object comes first, as gcc puts it
    if (runtime) { args.emplace_back(runtime->startup_object(is_dylib).string()); }
    args.emplace_back(obj_path_str);
    add_extra_inputs(args, linker_opts, "-L");
    if (runtime && !std::ranges::contains(linker_opts.library_paths, runtime->dir)) {
        args.emplace_back(fmt::format("-L{}", runtime->dir.string()));
    }
    // Auto-detected Win32 import-lib directories, so `-l` names resolve with no manual `-L`.
    for (const auto& dir : windows_import_lib_dirs(triple)) {
        args.emplace_back(fmt::format("-L{}", dir));
    }
    add_unix_libraries(args, linker_opts);
    add_builtins(args, linker_opts);
    // By path, so a search folder's own `libmingw32.a` is never taken for the runtime's
    if (runtime) {
        for (const auto& archive : runtime->archives()) { args.emplace_back(archive.string()); }
    }
    args.emplace_back("--gc-sections");
    if (linker_opts.strip) { args.emplace_back("--strip-all"); }
    args.emplace_back("-o");
    args.emplace_back(out_path_str);
    if (is_dylib) {
        // With no runtime there is no `DllMainCRTStartup` to default the entry to
        if (!runtime) { args.emplace_back("--Xlink=-noentry"); }
        return;
    }
    // The runtime enters at its own startup, which calls `main` and then `exit`
    args.emplace_back("-e");
    args.emplace_back(
        c_symbol(triple, runtime ? "mainCRTStartup" : entry_point(triple, linker_opts)));
    args.emplace_back("--subsystem");
    args.emplace_back("console");
    args.emplace_back(fmt::format("--stack={}", stack_size_of(triple, linker_opts)));
}

// MSVC environment on Windows
auto add_msvc_args(std::vector<std::string>&   args,
                   const llvm::Triple&         triple,
                   const std::string&          obj_path_str,
                   const std::string&          out_path_str,
                   const extra_linker_options& linker_opts,
                   bool                        is_dylib) -> void {
    args.emplace_back("lld-link");
    if (is_dylib) { args.emplace_back("/dll"); }
    args.emplace_back(obj_path_str);
    add_extra_inputs(args, linker_opts, "/libpath:");
    // Auto-detected Win32 import-lib directories, so `.lib` names resolve with no manual `-L`.
    for (const auto& dir : windows_import_lib_dirs(triple)) {
        args.emplace_back(fmt::format("/libpath:{}", dir));
    }
    for (const auto& lib : linker_opts.libraries) {
        args.emplace_back(lib.ends_with(".lib") ? lib : fmt::format("{}.lib", lib));
    }
    add_builtins(args, linker_opts);
    args.emplace_back("/opt:ref");
    args.emplace_back("/opt:icf");
    // CodeView goes to a PDB beside the image, which is where a debugger looks for it
    if (linker_opts.debug_info) { args.emplace_back("/debug"); }
    args.emplace_back(fmt::format("/out:{}", out_path_str));
    if (is_dylib) {
        args.emplace_back("/noentry");
    } else {
        // `/entry:` decorates the name itself, where `/include:` takes it as written
        args.emplace_back(fmt::format("/entry:{}", entry_point(triple, linker_opts)));
        args.emplace_back("/subsystem:console");
        args.emplace_back(fmt::format("/stack:{}", stack_size_of(triple, linker_opts)));
    }
}

auto add_wasm_args(std::vector<std::string>&   args,
                   const llvm::Triple&         triple,
                   const std::string&          obj_path_str,
                   const std::string&          out_path_str,
                   const extra_linker_options& linker_opts,
                   bool                        is_dylib) -> void {
    args.emplace_back("wasm-ld");
    if (is_dylib) {
        args.emplace_back("--no-entry");
        args.emplace_back("-shared");
    }
    args.emplace_back(obj_path_str);
    add_extra_inputs(args, linker_opts, "-L");
    add_unix_libraries(args, linker_opts);
    add_builtins(args, linker_opts);
    args.emplace_back("--gc-sections");
    if (linker_opts.strip) { args.emplace_back("--strip-all"); }
    args.emplace_back("-o");
    args.emplace_back(out_path_str);
    if (!is_dylib) {
        args.emplace_back("-e");
        args.emplace_back(entry_point(triple, linker_opts));
    }
    // The stack sits below the data in linear memory, which wasm-ld keeps 16-byte aligned
    if (!is_dylib) {
        args.emplace_back("-z");
        args.emplace_back(
            fmt::format("stack-size={}", llvm::alignTo(stack_size_of(triple, linker_opts), 16)));
    }
}

// What an ELF image that loads shared objects needs to find them when it runs
struct elf_dynamic_link {
    stdx::option<std::string>          interpreter;
    std::vector<std::filesystem::path> rpaths;
};

// An executable that loads shared objects names the dynamic linker, which otherwise never runs
[[nodiscard]] auto resolve_elf_dynamic_link(const llvm::Triple&                triple,
                                            const extra_linker_options&        linker_opts,
                                            const stdx::option<elf_c_library>& libc,
                                            bool                               is_dylib)
    -> stdx::result<elf_dynamic_link, diagnostic> {
    auto shared{linked_shared_objects(
        linker_opts.objects, linker_opts.libraries, linker_opts.library_paths)};
    // A C library's `libc.so` may be a linker script, which no search for shared objects finds
    if (libc && libc->shared && shared.empty()) { shared.emplace_back(libc->dir / "libc.so"); }
    if (shared.empty()) { return elf_dynamic_link{}; }

    elf_dynamic_link link;
    if (!is_dylib) {
        link.interpreter = dynamic_linker(triple);
        if (!link.interpreter) {
            return make_codegen_err(
                fmt::format("the program links the shared object '{}', and ghoti knows no "
                            "dynamic linker for '{}' to load it with",
                            shared.front().string(),
                            triple.str()),
                error::LINKING_FAILED);
        }
    }
    // A native build runs against the shared objects it linked, wherever they are
    if (is_native_target(triple)) {
        for (const auto& object : shared) {
            auto dir{std::filesystem::absolute(object.parent_path())};
            if (!std::ranges::contains(link.rpaths, dir)) {
                link.rpaths.emplace_back(std::move(dir));
            }
        }
    }
    return link;
}

// Default to ELF for Linux and other Unix-like systems
auto add_elf_args(std::vector<std::string>&          args,
                  const llvm::Triple&                triple,
                  const std::string&                 obj_path_str,
                  const std::string&                 out_path_str,
                  const extra_linker_options&        linker_opts,
                  const elf_dynamic_link&            dynamic,
                  const stdx::option<elf_c_library>& libc,
                  bool                               is_dylib) -> void {
    args.emplace_back("ld.lld");
    if (is_dylib) { args.emplace_back("-shared"); }
    // A program a C library starts is laid out as a C compiler's driver lays one out
    const bool starts_in_libc{libc && !is_dylib};
    if (starts_in_libc) {
        if (!libc->shared) { args.emplace_back("-static"); }
        // An unwinder finds a program's frames through the header only this asks for
        args.emplace_back("--eh-frame-hdr");
        for (const auto& object : libc->start_objects()) { args.emplace_back(object.string()); }
    }
    if (dynamic.interpreter) {
        args.emplace_back("--dynamic-linker");
        args.emplace_back(*dynamic.interpreter);
    }
    for (const auto& dir : dynamic.rpaths) {
        args.emplace_back("-rpath");
        args.emplace_back(dir.string());
    }
    args.emplace_back(obj_path_str);
    add_extra_inputs(args, linker_opts, "-L");
    add_unix_libraries(args, linker_opts);
    add_builtins(args, linker_opts);
    if (starts_in_libc) { args.emplace_back(libc->end_object().string()); }
    args.emplace_back("--gc-sections");
    if (linker_opts.strip) { args.emplace_back("--strip-all"); }
    args.emplace_back("-o");
    args.emplace_back(out_path_str);
    // The C library's start object holds `_start`, which a linker looks for by default
    if (!is_dylib && !starts_in_libc) {
        args.emplace_back("-e");
        args.emplace_back(entry_point(triple, linker_opts));
    }
    // `PT_GNU_STACK`'s size, which a C runtime may read as its threads' default
    if (!is_dylib) {
        args.emplace_back("-z");
        args.emplace_back(fmt::format("stack-size={}", stack_size_of(triple, linker_opts)));
    }
}

// How hard the linker optimizes bitcode, which it takes as a level from 0 to 3
auto add_lto_args(std::vector<std::string>& args,
                  const llvm::Triple&       triple,
                  target::opt_level         level) -> void {
    const auto lto_level{[&] {
        switch (level) {
        case target::opt_level::O0: return 0;
        case target::opt_level::O1: return 1;
        case target::opt_level::O3: return 3;
        default:                    return 2;
        }
    }()};
    if (triple.isOSWindows() && !triple.isWindowsGNUEnvironment()) {
        args.emplace_back(fmt::format("/opt:lldlto={}", lto_level));
    } else {
        args.emplace_back(fmt::format("--lto-O{}", lto_level));
    }
}

// Names the compiler builtins among lld's undefined symbols, which lib/compiler_rt should provide
[[nodiscard]] auto missing_builtins_hint(const llvm::Triple& triple,
                                         std::string_view    error_output,
                                         bool                linked_builtins) -> std::string {
    constexpr std::string_view marker{"undefined symbol: "};
    std::vector<std::string>   missing;
    for (usize pos{error_output.find(marker)}; pos != std::string_view::npos;
         pos = error_output.find(marker, pos + marker.size())) {
        const auto rest{stdx::string::substr(error_output, pos + marker.size())};
        const auto end{rest.find_first_of(" \r\n")};
        auto       symbol{strip_global_prefix(triple, stdx::string::substr(rest, 0, end))};
        if (is_compiler_rt_symbol(triple, symbol) && !std::ranges::contains(missing, symbol)) {
            missing.emplace_back(symbol);
        }
    }
    if (missing.empty()) { return {}; }
    const auto names{fmt::format("{}",
                                 fmt::join(missing | std::views::transform([](const auto& name) {
                                               return fmt::format("`{}`", name);
                                           }),
                                           ", "))};
    const bool one{missing.size() == 1};
    if (!linked_builtins) {
        return fmt::format("hint: {} {} compiler {}, and no builtins archive was linked (lib/"
                           "compiler_rt wasn't found, or --no-compiler-rt was given)",
                           names,
                           one ? "is a" : "are",
                           one ? "builtin" : "builtins");
    }
    return fmt::format("hint: {} {} compiler {}; lib/compiler_rt doesn't provide {} for '{}' yet",
                       names,
                       one ? "is a" : "are",
                       one ? "builtin" : "builtins",
                       one ? "it" : "them",
                       triple.str());
}

[[nodiscard]] auto run_link(const llvm::Triple&    triple,
                            gsl::span<std::string> arg_strings,
                            bool linked_builtins) -> stdx::result<void, diagnostic> {
    std::string              error_output;
    llvm::raw_string_ostream error_stream{error_output};
    llvm::raw_null_ostream   null_stream;
    bool                     success{false};

    {
        PROFILE_SCOPE("LLD Link Execution");
        auto args{arg_strings |
                  std::views::transform([](const auto& str) -> auto* { return str.c_str(); }) |
                  std::ranges::to<std::vector<const char*>>()};

        const std::jthread linker_thread([&] {
            if (triple.isOSDarwin()) {
                success = lld::macho::link(args, null_stream, error_stream, false, false);
            } else if (triple.isWindowsGNUEnvironment()) {
                success = lld::mingw::link(args, null_stream, error_stream, false, false);
            } else if (triple.isOSWindows()) {
                success = lld::coff::link(args, null_stream, error_stream, false, false);
            } else if (triple.isWasm()) {
                ghoti_lld_wasm_allow_lto();
                success = lld::wasm::link(args, null_stream, error_stream, false, false);
            } else {
                success = lld::elf::link(args, null_stream, error_stream, false, false);
            }
            if (lld::hasContext()) { lld::CommonLinkerContext::destroy(); }
        });
    }

    if (!success) {
        std::string message{
            fmt::format("Linking failed for target '{}':\n{}", triple.str(), error_output)};
        const auto add_hint{[&](std::string_view hint) {
            if (!message.ends_with('\n')) { message += '\n'; }
            message += hint;
        }};
        if (triple.isOSWindows() &&
            (error_output.contains("kernel32") || error_output.contains("shell32"))) {
            add_hint("hint: install the Windows SDK, build from a Developer Command Prompt (so "
                     "`LIB` is set), or set GHOTI_WIN_SYSROOT_LIB / pass -L pointing to a "
                     "directory that contains kernel32.lib");
        }
        // A library MinGW gcc built also calls C math the runtime supplies, which isn't a builtin
        const bool needs_mingw{
            triple.isWindowsGNUEnvironment() &&
            (error_output.contains("symbol: __mingw_") || error_output.contains("symbol: atexit"))};
        if (needs_mingw) {
            add_hint("hint: these come from the MinGW C runtime, which a library built by MinGW "
                     "gcc needs; name a MinGW lib directory (such as w64devkit's `lib`) with "
                     "--mingw-dir or the manifest's `link.mingw_dir`");
        } else if (const auto builtins_hint{
                       missing_builtins_hint(triple, error_output, linked_builtins)};
                   !builtins_hint.empty()) {
            add_hint(builtins_hint);
        }
        if (triple.isOSDarwin() && !resolve_darwin_sdk()) {
            add_hint("hint: no macOS SDK was found; set SDKROOT to one, or keep the "
                     "`lib/libc/darwin` directory that ships next to ghoti");
        }
        return make_codegen_err(std::move(message), error::LINKING_FAILED);
    }
    return {};
}

[[nodiscard]] auto equals_ignore_case(std::string_view a, std::string_view b) -> bool {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<u8>(x)) == std::tolower(static_cast<u8>(y));
    });
}

// Whether `dir` holds an import library the linker would take for `-l<library>`
[[nodiscard]] auto has_import_library(const std::filesystem::path& dir, std::string_view library)
    -> bool {
    const std::array candidates{fmt::format("{}.lib", library),
                                fmt::format("lib{}.a", library),
                                fmt::format("lib{}.dll.a", library),
                                fmt::format("{}.dll.a", library)};
    std::error_code  ec;
    for (const auto& entry : std::filesystem::directory_iterator{dir, ec}) {
        const auto name{entry.path().filename().string()};
        for (const auto& candidate : candidates) {
            if (equals_ignore_case(name, candidate)) { return true; }
        }
    }
    return false;
}

// The object's references to `symbol`, decorated as 32-bit x86 decorates a stdcall name: `_f@8`
[[nodiscard]] auto x86_decorated_name(const std::vector<std::string>& undefined,
                                      std::string_view                symbol) -> std::string {
    const auto prefix{fmt::format("_{}@", symbol)};
    for (std::string_view name : undefined) {
        if (name.starts_with("__imp_")) { name.remove_prefix(6); }
        if (name.starts_with(prefix) && name.size() > prefix.size()) { return std::string{name}; }
    }
    return fmt::format("_{}", symbol);
}

// Windows needs an import library per DLL, which only an SDK or MinGW sysroot ships; any the
// program uses that can't be found is written into `dir` from the symbols it imports
[[nodiscard]] auto write_missing_import_libraries(const llvm::Triple&          triple,
                                                  const std::filesystem::path& object_file,
                                                  const extra_linker_options&  linker_opts,
                                                  const std::filesystem::path& dir)
    -> stdx::result<bool, diagnostic> {
    std::vector<std::filesystem::path> search{linker_opts.library_paths.begin(),
                                              linker_opts.library_paths.end()};
    for (auto& found : windows_import_lib_dirs(triple)) { search.emplace_back(std::move(found)); }

    std::vector<std::string> undefined;
    if (triple.getArch() == llvm::Triple::x86) { undefined = undefined_symbols(object_file); }

    bool wrote{false};
    for (const auto& library : linker_opts.libraries) {
        const auto found{std::ranges::any_of(
            search, [&](const auto& path) { return has_import_library(path, library); })};
        if (found) { continue; }

        std::vector<llvm::object::COFFShortExport> exports;
        for (const auto& lib_import : linker_opts.imports) {
            if (!equals_ignore_case(lib_import.library, library)) { continue; }
            llvm::object::COFFShortExport entry;
            entry.Data = lib_import.data;
            if (triple.getArch() == llvm::Triple::x86) {
                // The decorated name is what the object references; the DLL exports it bare
                entry.SymbolName = x86_decorated_name(undefined, lib_import.symbol);
                entry.Name       = fmt::format("_{}", lib_import.symbol);
            } else {
                entry.Name = lib_import.symbol;
            }
            exports.emplace_back(std::move(entry));
        }
        if (exports.empty()) { continue; }

        const auto path{(dir / fmt::format("{}.lib", library)).string()};
        if (auto error{llvm::object::writeImportLibrary(
                fmt::format("{}.dll", library),
                path,
                exports,
                static_cast<llvm::COFF::MachineTypes>(coff_machine(triple)),
                triple.isWindowsGNUEnvironment())}) {
            return make_codegen_err(fmt::format("failed to write an import library for '{}': {}",
                                                library,
                                                llvm::toString(std::move(error))),
                                    error::LINKING_FAILED);
        }
        wrote = true;
    }
    return wrote;
}

// Gathers the DWARF a Mach-O image's objects hold, which go with the build, into a dSYM beside it
[[nodiscard]] auto write_dsym(const std::filesystem::path& image)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    auto bundle{image};
    bundle += ".dSYM";
    std::vector<std::string> arg_strings{"dsymutil", image.string(), "-o", bundle.string()};
    auto args{arg_strings |
              std::views::transform([](std::string& str) -> char* { return str.data(); }) |
              std::ranges::to<std::vector<char*>>()};

    i32 status{1};
    {
        // A thread of its own, as each lld driver gets, for the stack it needs
        const std::jthread worker([&] {
            status = dsymutil_main(static_cast<int>(args.size()), args.data(), llvm::ToolContext{});
        });
    }
    if (status != 0) {
        return make_codegen_err(fmt::format("could not write the debug info of '{}' to '{}'",
                                            image.string(),
                                            bundle.string()),
                                error::LINKING_FAILED);
    }
    return {};
}

constexpr std::string_view ELF_C_LIBRARY{"c"};

// On hosted ELF, code compiled with `link_libc` false can't have a C library arrive at its link
[[nodiscard]] auto check_expected_c_library(const llvm::Triple&         triple,
                                            const c_library_choice&     chosen,
                                            const extra_linker_options& linker_opts)
    -> stdx::result<void, diagnostic> {
    const bool hosted_elf{triple.isOSBinFormatELF() && triple.getOS() != llvm::Triple::UnknownOS};
    const bool surprised{hosted_elf && chosen.linked && linker_opts.link_libc == false};
    if (!surprised) { return {}; }
    return make_codegen_err(
        fmt::format("the link brings the C library ({}), which the build did not know when it "
                    "compiled; pass `--c-runtime libc`, or name the library with `-l` or the "
                    "manifest's `link.libraries` where the build sees it first",
                    chosen.reason.value_or("an input needs it")),
        error::LINKING_FAILED);
}

// The C library folder a Linux link that brings one takes it from
[[nodiscard]] auto resolve_elf_c_library(const llvm::Triple&         triple,
                                         const extra_linker_options& linker_opts,
                                         const c_library_choice&     chosen,
                                         bool                        is_dylib)
    -> stdx::result<stdx::option<elf_c_library>, diagnostic> {
    if (!triple.isOSLinux() || !chosen.linked) { return stdx::none; }
    auto found{find_elf_c_library(triple, linker_opts)};
    if (found) { return stdx::option<elf_c_library>{std::move(*found)}; }
    // A shared library may leave what it calls to the program that loads it
    const bool asked{linker_opts.runtime == c_runtime::LIBC || linker_opts.libc_dir};
    if (is_dylib && !asked) { return stdx::none; }
    return stdx::err{std::move(found.error())};
}

[[nodiscard]] auto link_image(const std::filesystem::path&  object_file,
                              const std::filesystem::path&  output_file,
                              const target::target_options& target_opts,
                              const extra_linker_options&   linker_opts,
                              bool is_dylib) -> stdx::result<void, diagnostic> {
    const auto               triple{target::resolve_target_triple(target_opts.triple_str)};
    const auto               obj_path_str{object_file.string()};
    const auto               out_path_str{output_file.string()};
    std::vector<std::string> args;

    // Import libraries written for this link are searched after every other library directory
    stdx::option<tempdir>              import_dir;
    std::vector<std::filesystem::path> library_paths{linker_opts.library_paths.begin(),
                                                     linker_opts.library_paths.end()};
    auto                               effective_opts{linker_opts};
    std::vector<library_import> imports{linker_opts.imports.begin(), linker_opts.imports.end()};
    std::vector<std::string> libraries{linker_opts.libraries.begin(), linker_opts.libraries.end()};
    const auto               mingw{TRY(resolve_mingw_runtime(triple, linker_opts))};
    const auto               c_library{TRY(choose_c_library(triple, linker_opts))};
    TRY(check_expected_c_library(triple, c_library, linker_opts));
    // On Linux a linked C library starts the program, and its folder is where `-lc` is found
    const auto elf_libc{TRY(resolve_elf_c_library(triple, linker_opts, c_library, is_dylib))};
    if (elf_libc) {
        library_paths.emplace_back(elf_libc->dir);
        effective_opts.library_paths = library_paths;
    }
    // Nothing else on the link line is the library the inputs or the options call for
    const bool found_or_elsewhere{elf_libc || !triple.isOSLinux()};
    if (c_library.names_library && triple.isOSBinFormatELF() && found_or_elsewhere) {
        libraries.emplace_back(ELF_C_LIBRARY);
        effective_opts.libraries = libraries;
    }
    // The runtime's archives call builtins such as `___chkstk_ms`, which gcc's libgcc would supply,
    // and code the linker compiles from bitcode calls whichever builtins its codegen picks
    if ((mingw || linker_opts.lto) && !effective_opts.builtins && linker_opts.compiler_rt) {
        effective_opts.builtins =
            TRY(linker_opts.compiler_rt->builder->build(target_opts, *linker_opts.compiler_rt));
    }
    // The runtime's C library supplies what C objects call, where otherwise ucrtbase is imported
    if (triple.isOSWindows() && !mingw && !linker_opts.c_objects.empty()) {
        auto runtime{c_runtime_imports(triple, linker_opts.c_objects)};
        if (!runtime.empty()) {
            imports.insert(imports.end(),
                           std::make_move_iterator(runtime.begin()),
                           std::make_move_iterator(runtime.end()));
            if (!std::ranges::contains(libraries, WINDOWS_C_RUNTIME)) {
                libraries.emplace_back(WINDOWS_C_RUNTIME);
            }
            effective_opts.imports   = imports;
            effective_opts.libraries = libraries;
        }
    }
    if (triple.isOSWindows() && !effective_opts.imports.empty()) {
        import_dir.emplace("ghoti_import_libs");
        if (TRY(write_missing_import_libraries(
                triple, object_file, effective_opts, import_dir->path))) {
            library_paths.emplace_back(import_dir->path);
            effective_opts.library_paths = library_paths;
        }
    }
    std::vector<std::filesystem::path> inputs{object_file};
    inputs.insert(inputs.end(), linker_opts.objects.begin(), linker_opts.objects.end());
    // A bare object brings no entry code of ghoti's, and starts at its own `main`
    if (triple.isOSWindows() && !effective_opts.entry &&
        !defines_symbol(inputs, triple, GHOTI_WINDOWS_ENTRY).value_or(false)) {
        effective_opts.entry = "main";
    }
    // A linker only warns when nothing defines the entry, and the program then can't start
    if (!is_dylib) {
        // A C runtime holds the program's first instruction, and calls its `main`
        const auto entry{mingw || elf_libc ? std::string{"main"}
                                           : entry_point(triple, effective_opts)};
        if (defines_symbol(inputs, triple, entry) == false) {
            return make_codegen_err(
                fmt::format("none of the inputs defines '{}', where a program for '{}' starts; an "
                            "object built without ghoti's entry code needs another that brings it",
                            entry,
                            triple.str()),
                error::LINKING_FAILED);
        }
    }
    // A runtime-free link brings the TLS directory, rooted since exe accesses skip `_tls_index`
    std::vector<std::filesystem::path> objects{linker_opts.objects.begin(),
                                               linker_opts.objects.end()};
    const bool tls_support{triple.isOSWindows() && !mingw && uses_thread_locals(inputs)};
    if (tls_support) {
        if (!import_dir) { import_dir.emplace("ghoti_import_libs"); }
        objects.emplace_back(TRY(write_windows_tls_archive(target_opts, import_dir->path)));
        effective_opts.objects = objects;
    }
    const auto& opts{effective_opts};

    if (triple.isOSDarwin()) {
        add_darwin_args(args, triple, obj_path_str, out_path_str, opts, is_dylib);
    } else if (triple.isWindowsGNUEnvironment()) {
        add_mingw_args(args, triple, obj_path_str, out_path_str, opts, mingw, is_dylib);
    } else if (triple.isOSWindows()) {
        add_msvc_args(args, triple, obj_path_str, out_path_str, opts, is_dylib);
    } else if (triple.isWasm()) {
        add_wasm_args(args, triple, obj_path_str, out_path_str, opts, is_dylib);
    } else {
        const auto dynamic{TRY(resolve_elf_dynamic_link(triple, opts, elf_libc, is_dylib))};
        add_elf_args(args, triple, obj_path_str, out_path_str, opts, dynamic, elf_libc, is_dylib);
    }
    if (linker_opts.lto) { add_lto_args(args, triple, target_opts.level); }
    if (tls_support) {
        const auto directory{c_symbol(triple, "_tls_used")};
        if (triple.isWindowsGNUEnvironment()) {
            args.insert(args.end(), {"-u", directory});
        } else {
            args.emplace_back(fmt::format("/include:{}", directory));
        }
    }
    TRY(run_link(triple, args, linker_opts.builtins.has_value()));
    if (triple.isOSDarwin() && linker_opts.debug_info) { TRY(write_dsym(output_file)); }

    // Ensure the output carries executable permissions on POSIX systems
    std::error_code ec;
    std::filesystem::permissions(
        output_file, exe_permissions, std::filesystem::perm_options::add, ec);
    if (ec) {
        return make_codegen_err(
            fmt::format("Failed to edit executable permissions:\n{}", ec.message()),
            error::PERMISSIONS_ERROR);
    }
    return {};
}

} // namespace

auto link_executable(const std::filesystem::path&  object_file,
                     const std::filesystem::path&  output_file,
                     const target::target_options& target_opts,
                     const extra_linker_options&   linker_opts) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    return link_image(object_file, output_file, target_opts, linker_opts, false);
}

auto create_static_library(const std::filesystem::path&           output_file,
                           gsl::span<const std::filesystem::path> object_files,
                           const target::target_options&          target_opts)
    -> stdx::result<void, diagnostic> {
    const auto triple{target::resolve_target_triple(target_opts.triple_str)};
    const auto kind{llvm::object::Archive::getDefaultKindForTriple(triple)};

    const auto unreadable{[](const std::filesystem::path& path, llvm::Error problem) {
        return make_codegen_err(fmt::format("Failed to read object file '{}' for archiving: {}",
                                            path.string(),
                                            llvm::toString(std::move(problem))),
                                error::OBJECT_READ_FAILED);
    }};

    // An archive's members borrow from the archive they came out of until the new one is written
    std::vector<llvm::object::OwningBinary<llvm::object::Archive>> opened;
    std::vector<llvm::NewArchiveMember>                            members;
    members.reserve(object_files.size());
    for (const auto& obj_path : object_files) {
        llvm::file_magic magic;
        if (const auto ec{llvm::identify_magic(obj_path.string(), magic)}; ec) {
            return unreadable(obj_path, llvm::errorCodeToError(ec));
        }
        if (magic != llvm::file_magic::archive) {
            auto member{llvm::NewArchiveMember::getFile(obj_path.string(), false)};
            if (!member) { return unreadable(obj_path, member.takeError()); }
            members.emplace_back(std::move(*member));
            continue;
        }

        auto buffer{llvm::MemoryBuffer::getFile(obj_path.string())};
        if (!buffer) { return unreadable(obj_path, llvm::errorCodeToError(buffer.getError())); }
        auto archive{llvm::object::Archive::create((*buffer)->getMemBufferRef())};
        if (!archive) { return unreadable(obj_path, archive.takeError()); }
        const auto& kept{opened.emplace_back(std::move(*archive), std::move(*buffer))};
        llvm::Error problem{llvm::Error::success()};
        for (const auto& child : kept.getBinary()->children(problem)) {
            auto member{llvm::NewArchiveMember::getOldMember(child, false)};
            if (!member) { return unreadable(obj_path, member.takeError()); }
            members.emplace_back(std::move(*member));
        }
        if (problem) { return unreadable(obj_path, std::move(problem)); }
    }

    // Make parent directories to prevent creation error
    if (output_file.has_parent_path()) {
        std::error_code ec;

        std::filesystem::create_directories(output_file.parent_path(), ec);
        if (ec) {
            return make_codegen_err(fmt::format("Failed to create parent directories for file '{}'",
                                                output_file.string()),
                                    error::DIRECTORY_CREATION_FAILED);
        }
    }

    // Write out the archive
    auto write_err{llvm::writeArchive(
        output_file.string(), members, llvm::SymtabWritingMode::NormalSymtab, kind, true, false)};
    if (write_err) {
        return make_codegen_err(fmt::format("Failed to create static archive '{}': {}",
                                            output_file.string(),
                                            llvm::toString(std::move(write_err))),
                                error::ARCHIVING_FAILED);
    }
    return {};
}

auto link_relocatable(gsl::span<const std::filesystem::path> object_files,
                      const std::filesystem::path&           output_file,
                      const target::target_options& target_opts) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    const auto triple{target::resolve_target_triple(target_opts.triple_str)};
    if (triple.isOSWindows() || triple.isOSDarwin()) {
        return make_codegen_err(
            fmt::format("objects can't be merged into one for '{}', whose linker has no step for "
                        "it; archive them with build-lib, or build each on its own",
                        triple.str()),
            error::LINKING_FAILED);
    }

    std::vector<std::string> args{
        triple.isWasm() ? "wasm-ld" : "ld.lld", "-r", "-o", output_file.string()};
    for (const auto& object : object_files) { args.emplace_back(object.string()); }
    return run_link(triple, args, false);
}

auto link_dynamic_library(const std::filesystem::path&  object_file,
                          const std::filesystem::path&  output_file,
                          const target::target_options& target_opts,
                          const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    return link_image(object_file, output_file, target_opts, linker_opts, true);
}

} // namespace ghoti::codegen
