#include "codegen/c_library.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/std.h>
#include <gsl/span>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Error.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "codegen/elf_dynamic.hh"
#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/linker.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/runtime_libcalls.hh"
#include "support/env.hh"
#include "support/string_utils.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::codegen {

namespace {

// What ucrtbase.dll exports, which is where Windows keeps the C library
constexpr std::array UCRT_EXPORTS{
#include "ucrt_exports.inc"
};

constexpr auto UCRT_EXPORT_SET{std::apply(
    [](const auto&... exported) { return string_utils::make_constexpr_set(exported...); },
    UCRT_EXPORTS)};

// What a Linux C library exports, in order, which tells a call into it from one into the program
constexpr auto LINUX_LIBC_EXPORTS{std::to_array<std::string_view>({
#include "linux_libc_exports.inc"
})};
static_assert(std::ranges::is_sorted(LINUX_LIBC_EXPORTS));

constexpr std::string_view IMPORT_PREFIX{"__imp_"};
constexpr std::string_view C_LIBRARY{"c"};

// The object a program that isn't position-independent starts in, which calls the library's start
constexpr std::string_view START_OBJECT{"crt1.o"};

[[nodiscard]] auto is_file(const std::filesystem::path& path) -> bool {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

// The folders this machine may keep its C library in, the likeliest first
[[nodiscard]] auto native_c_library_dirs(const llvm::Triple& triple)
    -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> dirs;
    // The loader sits beside the library it belongs to wherever that isn't a standard folder
    if (const auto loader{dynamic_linker(triple)}) {
        dirs.emplace_back(std::filesystem::path{*loader}.parent_path());
    }
    const auto multiarch{
        fmt::format("{}-linux-{}", triple.getArchName().str(), triple.isMusl() ? "musl" : "gnu")};
    for (const std::string_view root : {"/usr/lib", "/lib"}) {
        dirs.emplace_back(std::filesystem::path{root} / multiarch);
    }
    for (const std::string_view dir : {"/usr/lib64", "/usr/lib", "/lib64", "/lib"}) {
        dirs.emplace_back(dir);
    }
    if (const auto listed{get_env("LIBRARY_PATH")}) {
        for (const auto dir : string_utils::split(*listed, ":")) {
            if (!dir.empty()) { dirs.emplace_back(dir); }
        }
    }
    return dirs;
}

// What makes an ELF link bring a C library, and whether the link names the library itself
struct elf_need {
    std::string reason;
    bool        named{false};
    // Whether only the C library supplies it, so a link that leaves the library out can't work
    bool only_libc{false};
};

// The first thing among an ELF link's inputs and libraries that brings a C library
[[nodiscard]] auto find_elf_need(const llvm::Triple& triple, const extra_linker_options& opts)
    -> stdx::option<elf_need> {
    for (const auto& library : opts.libraries) {
        const std::string_view name{library};
        const bool             file{name.starts_with(':') && is_c_library_name(name.substr(1))};
        if (name == C_LIBRARY || file) {
            return elf_need{.reason = fmt::format("the link names `-l{}`", name), .named = true};
        }
    }
    for (const auto& input : opts.objects) {
        if (is_c_library_name(input.filename().string())) {
            return elf_need{.reason = fmt::format("{} is a C library", input.filename()),
                            .named  = true};
        }
    }

    const auto shared{linked_shared_objects(opts.objects, opts.libraries, opts.library_paths)};
    if (const auto loaded{find_c_library_dependency(shared, opts.library_paths)}) {
        return elf_need{.reason =
                            fmt::format("{} loads '{}'", loaded->object.filename(), loaded->name)};
    }
    // Only the C library's loader gives a shared object's thread-locals their storage
    if (const auto with_tls{std::ranges::find_if(shared, keeps_thread_locals)};
        with_tls != shared.end()) {
        return elf_need{.reason    = fmt::format("{} has thread-locals, which the C library's "
                                                 "loader sets up",
                                                 with_tls->filename()),
                        .only_libc = true};
    }

    // A unit of the program leaves undefined what another unit defines, which is no call out
    std::vector<std::filesystem::path> handed;
    std::ranges::copy_if(opts.objects, std::back_inserter(handed), [&](const auto& input) {
        return !std::ranges::contains(opts.units, input);
    });
    for (const auto& symbol : unresolved_symbols(handed, triple)) {
        const bool libc_only{std::ranges::binary_search(LINUX_LIBC_EXPORTS, symbol.name) &&
                             !is_compiler_rt_symbol(triple, symbol.name)};
        if (libc_only) {
            return elf_need{.reason = fmt::format("{} calls '{}', which the C library supplies",
                                                  symbol.input.filename(),
                                                  symbol.name)};
        }
    }
    return stdx::none;
}

[[nodiscard]] auto choose_for_elf(const llvm::Triple& triple, const extra_linker_options& opts)
    -> stdx::result<c_library_choice, diagnostic> {
    auto need{find_elf_need(triple, opts)};
    if (opts.runtime == c_runtime::NONE) {
        if (need && need->only_libc) {
            return make_codegen_err(
                fmt::format("{}, so the program can't go without one; pass `--c-runtime libc`",
                            need->reason),
                error::LINKING_FAILED);
        }
        c_library_choice set_aside;
        if (need) { set_aside.reason = std::move(need->reason); }
        return set_aside;
    }
    if (need) {
        return c_library_choice{
            .linked = true, .reason = std::move(need->reason), .names_library = !need->named};
    }
    if (opts.runtime == c_runtime::LIBC) {
        return c_library_choice{.linked        = true,
                                .reason        = std::string{"`--c-runtime libc` asks for it"},
                                .names_library = true};
    }
    return c_library_choice{};
}

[[nodiscard]] auto choose_for_windows(const llvm::Triple& triple, const extra_linker_options& opts)
    -> stdx::result<c_library_choice, diagnostic> {
    if (TRY(resolve_mingw_runtime(triple, opts))) {
        return c_library_choice{.linked = true,
                                .reason = std::string{"the link brings the MinGW C runtime"}};
    }
    if (opts.runtime == c_runtime::LIBC) {
        return c_library_choice{.linked = true,
                                .reason = std::string{"`--c-runtime libc` asks for it"}};
    }
    const auto imports{c_runtime_imports(triple, opts.c_objects)};
    if (imports.empty()) { return c_library_choice{}; }
    return c_library_choice{.linked = true,
                            .reason = fmt::format("a C object calls '{}', which {} supplies",
                                                  imports.front().symbol,
                                                  WINDOWS_C_RUNTIME)};
}

} // namespace

auto c_runtime_imports(const llvm::Triple& triple, gsl::span<const std::filesystem::path> objects)
    -> std::vector<library_import> {
    std::vector<library_import> imports;
    for (const auto& path : objects) {
        for (const auto& undefined : undefined_symbols(path)) {
            std::string_view name{undefined};
            if (name.starts_with(IMPORT_PREFIX)) { name.remove_prefix(IMPORT_PREFIX.size()); }
            // 32-bit x86 puts an underscore ahead of every C name
            if (triple.getArch() == llvm::Triple::x86 && name.starts_with('_')) {
                name.remove_prefix(1);
            }
            const bool known{UCRT_EXPORT_SET.contains(name)};
            if (known && !std::ranges::contains(imports, name, &library_import::symbol)) {
                imports.emplace_back<library_import>(
                    {std::string{WINDOWS_C_RUNTIME}, std::string{name}, false});
            }
        }
    }
    return imports;
}

auto resolve_mingw_runtime(const llvm::Triple& triple, const extra_linker_options& linker_opts)
    -> stdx::result<stdx::option<mingw_runtime>, diagnostic> {
    if (linker_opts.runtime == c_runtime::NONE) { return stdx::none; }
    if (!triple.isWindowsGNUEnvironment()) {
        if (linker_opts.runtime == c_runtime::MINGW) {
            return make_codegen_err(
                fmt::format("the MinGW C runtime links only for a windows-gnu target, not '{}'",
                            triple.str()),
                error::LINKING_FAILED);
        }
        return stdx::none;
    }

    // A named directory is used as named, otherwise the runtime that ships with ghoti
    stdx::option<mingw_runtime> runtime;
    if (linker_opts.mingw_dir) {
        runtime = mingw_runtime_in(*linker_opts.mingw_dir, triple);
        if (!runtime) {
            return make_codegen_err(
                fmt::format("{} is not a MinGW lib directory for '{}', which holds crt2.o, "
                            "libmingw32.a and libmingwex.a built for its machine",
                            *linker_opts.mingw_dir,
                            triple.str()),
                error::LINKING_FAILED);
        }
    } else {
        runtime = shipped_mingw_runtime(triple);
    }
    // windows-gnu's C library is the MinGW runtime, so asking for either asks for it
    const bool asked{linker_opts.runtime == c_runtime::MINGW ||
                     linker_opts.runtime == c_runtime::LIBC};
    if (asked && !runtime) {
        return make_codegen_err(
            fmt::format("no MinGW C runtime ships with ghoti for '{}'; name a MinGW lib directory "
                        "with --mingw-dir",
                        triple.str()),
            error::LINKING_FAILED);
    }
    if (!runtime || asked) { return runtime; }

    std::vector<std::filesystem::path> search{linker_opts.library_paths.begin(),
                                              linker_opts.library_paths.end()};
    search.emplace_back(runtime->dir);
    if (find_runtime_need(*runtime, linker_opts.objects, linker_opts.libraries, search)) {
        return runtime;
    }
    return stdx::none;
}

auto elf_c_library::start_objects() const -> std::vector<std::filesystem::path> {
    return {dir / START_OBJECT, dir / "crti.o"};
}

auto elf_c_library::end_object() const -> std::filesystem::path { return dir / "crtn.o"; }

auto elf_c_library_in(const std::filesystem::path& dir, const llvm::Triple& triple)
    -> stdx::option<elf_c_library> {
    const bool shared{is_file(dir / "libc.so")};
    if (!shared && !is_file(dir / "libc.a")) { return stdx::none; }
    elf_c_library found{.dir = dir, .shared = shared};
    const auto    starts{found.start_objects()};
    if (!std::ranges::all_of(starts, is_file) || !is_file(found.end_object())) {
        return stdx::none;
    }

    // A machine keeps the libraries of each architecture it builds for in folders of their own
    auto object{llvm::object::ObjectFile::createObjectFile(starts.front().string())};
    if (!object) {
        llvm::consumeError(object.takeError());
        return stdx::none;
    }
    if (object->getBinary()->getArch() != triple.getArch()) { return stdx::none; }
    return found;
}

auto find_elf_c_library(const llvm::Triple& triple, const extra_linker_options& linker_opts)
    -> stdx::result<elf_c_library, diagnostic> {
    if (linker_opts.libc_dir) {
        if (auto named{elf_c_library_in(*linker_opts.libc_dir, triple)}) { return *named; }
        return make_codegen_err(
            fmt::format("{} is not a C library folder for '{}', which holds crt1.o, crti.o, "
                        "crtn.o and libc built for its machine",
                        *linker_opts.libc_dir,
                        triple.str()),
            error::LINKING_FAILED);
    }
    for (const auto& dir : linker_opts.library_paths) {
        if (auto found{elf_c_library_in(dir, triple)}) { return *found; }
    }
    // Another machine's folders hold nothing a cross build can link
    if (is_native_target(triple)) {
        for (const auto& dir : native_c_library_dirs(triple)) {
            if (auto found{elf_c_library_in(dir, triple)}) { return *found; }
        }
    }
    return make_codegen_err(
        fmt::format("no C library for '{}' was found; name the folder that holds its crt1.o and "
                    "libc with --libc-dir",
                    triple.str()),
        error::LINKING_FAILED);
}

auto choose_c_library(const llvm::Triple& triple, const extra_linker_options& linker_opts)
    -> stdx::result<c_library_choice, diagnostic> {
    // libSystem holds the system calls themselves, so no macOS program goes without it
    if (triple.isOSDarwin()) {
        return c_library_choice{.linked = true,
                                .reason = std::string{"every macOS program links libSystem"}};
    }
    if (triple.isOSWindows()) { return choose_for_windows(triple, linker_opts); }
    // Reports the MinGW runtime asked for on a target that has none
    TRY(resolve_mingw_runtime(triple, linker_opts));

    const bool hosted_elf{triple.isOSBinFormatELF() && triple.getOS() != llvm::Triple::UnknownOS};
    if (hosted_elf) { return choose_for_elf(triple, linker_opts); }
    if (linker_opts.runtime == c_runtime::LIBC) {
        return make_codegen_err(
            fmt::format("ghoti links no C library for '{}', so `--c-runtime libc` has nothing to "
                        "bring",
                        triple.str()),
            error::LINKING_FAILED);
    }
    return c_library_choice{};
}

auto choose_c_library(const target::target_options& target_opts,
                      const extra_linker_options&   linker_opts)
    -> stdx::result<c_library_choice, diagnostic> {
    return choose_c_library(target::resolve_target_triple(target_opts.triple_str), linker_opts);
}

} // namespace ghoti::codegen
