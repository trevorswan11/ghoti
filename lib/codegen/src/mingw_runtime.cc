#include "codegen/mingw_runtime.hh"
#include "target/triple.hh"

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Object/SymbolicFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/hash.hh>
#include <stdx/option.hh>

#include "codegen/target.hh"
#include "module/stdlib.hh"

namespace ghoti::codegen {

namespace {

using name_set = ankerl::unordered_dense::
    set<std::string, stdx::string_transparent_hash, stdx::string_transparent_eq>;

[[nodiscard]] auto is_file(const std::filesystem::path& path) -> bool {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

// Calls `each` with every symbol `binary` defines or leaves undefined, by `undefined`
template <typename F>
auto each_symbol(const llvm::object::Binary& binary, bool undefined, F&& each) -> void {
    const auto* object{llvm::dyn_cast<llvm::object::SymbolicFile>(&binary)};
    if (!object) { return; }
    for (const auto& symbol : object->symbols()) {
        auto flags{symbol.getFlags()};
        if (!flags) {
            llvm::consumeError(flags.takeError());
            continue;
        }
        const bool is_undefined{(*flags & llvm::object::SymbolRef::SF_Undefined) != 0};
        if (is_undefined != undefined) { continue; }
        if (!undefined && !(*flags & llvm::object::SymbolRef::SF_Global)) { continue; }
        std::string              name;
        llvm::raw_string_ostream out{name};
        if (auto error{symbol.printName(out)}) {
            llvm::consumeError(std::move(error));
            continue;
        }
        each(std::string_view{name});
    }
}

// Calls `each` with every object in the file at `path`, an archive's members one at a time
template <typename F> auto each_object(const std::filesystem::path& path, F&& each) -> void {
    auto buffer{llvm::MemoryBuffer::getFile(path.string(), false, false)};
    if (!buffer) { return; }
    auto binary{llvm::object::createBinary((*buffer)->getMemBufferRef())};
    if (!binary) {
        llvm::consumeError(binary.takeError());
        return;
    }
    const auto* archive{llvm::dyn_cast<llvm::object::Archive>(binary->get())};
    if (!archive) {
        each(**binary);
        return;
    }

    llvm::Error problem{llvm::Error::success()};
    for (const auto& child : archive->children(problem)) {
        auto member{child.getAsBinary()};
        if (!member) {
            llvm::consumeError(member.takeError());
            continue;
        }
        each(**member);
    }
    llvm::consumeError(std::move(problem));
}

// What the runtime's startup object and its own archives define
[[nodiscard]] auto runtime_symbols(const mingw_runtime& runtime) -> name_set {
    name_set   defined;
    const auto add{[&](std::string_view name) { defined.emplace(name); }};
    for (const auto* file : {"crt2.o", "libmingw32.a", "libmingwex.a"}) {
        each_object(runtime.dir / file,
                    [&](const llvm::object::Binary& binary) { each_symbol(binary, false, add); });
    }
    return defined;
}

} // namespace

auto c_runtime_name(c_runtime runtime) noexcept -> std::string_view {
    switch (runtime) {
    case c_runtime::DETECT: return "detect";
    case c_runtime::NONE:   return "none";
    case c_runtime::MINGW:  return "mingw";
    case c_runtime::LIBC:   return "libc";
    }
    return "detect";
}

auto parse_c_runtime(std::string_view name) noexcept -> stdx::option<c_runtime> {
    for (const auto runtime :
         {c_runtime::DETECT, c_runtime::NONE, c_runtime::MINGW, c_runtime::LIBC}) {
        if (name == c_runtime_name(runtime)) { return runtime; }
    }
    return stdx::none;
}

auto mingw_runtime::startup_object(bool is_dylib) const -> std::filesystem::path {
    return dir / (is_dylib ? "dllcrt2.o" : "crt2.o");
}

auto mingw_runtime::archives() const -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> found;
    const auto                         add{[&](std::string_view name) {
        if (auto path{dir / fmt::format("lib{}.a", name)}; is_file(path)) {
            found.emplace_back(std::move(path));
        }
    }};
    for (const std::string_view name : {"mingw32", "mingwex", "moldname"}) { add(name); }
    add(c_library);
    // gcc's set, then the two a gcc-built archive most often needs without naming them
    for (const std::string_view name :
         {"winpthread", "kernel32", "advapi32", "shell32", "user32", "ntdll", "uuid"}) {
        add(name);
    }
    return found;
}

auto is_mingw_runtime_dir(const std::filesystem::path& dir, const llvm::Triple& triple) -> bool {
    // A runtime with mingwex folded into `libmingw32.a`, as Zig builds one, has no `libmingwex.a`
    for (const auto* file : {"crt2.o", "libmingw32.a"}) {
        if (!is_file(dir / file)) { return false; }
    }

    // `lib` and `lib32` of one install hold the same names for different machines
    auto object{llvm::object::ObjectFile::createObjectFile((dir / "crt2.o").string())};
    if (!object) {
        llvm::consumeError(object.takeError());
        return false;
    }
    const auto* coff{llvm::dyn_cast<llvm::object::COFFObjectFile>(object->getBinary())};
    return coff && coff->getMachine() == coff_machine(triple);
}

auto mingw_runtime_in(const std::filesystem::path& dir, const llvm::Triple& triple)
    -> stdx::option<mingw_runtime> {
    if (!is_mingw_runtime_dir(dir, triple)) { return stdx::none; }
    mingw_runtime runtime{.dir = dir};
    if (!is_file(dir / "libmsvcrt.a") && is_file(dir / "libucrt.a")) { runtime.c_library = "ucrt"; }
    return runtime;
}

auto shipped_mingw_runtime(const llvm::Triple& triple) -> stdx::option<mingw_runtime> {
    const auto runtimes{mod::find_mingw_runtimes()};
    if (!runtimes) { return stdx::none; }
    return mingw_runtime_in(*runtimes / std::string{target::normalized_target_arch(triple)},
                            triple);
}

auto find_library_archive(std::string_view                       library,
                          gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<std::filesystem::path> {
    // `-l:name` names the file itself
    if (library.starts_with(':')) {
        library.remove_prefix(1);
        for (const auto& dir : search_dirs) {
            if (is_file(dir / library)) { return dir / library; }
        }
        return stdx::none;
    }

    // The order lld's MinGW driver tries, which prefers an import library to a static one
    const std::array candidates{fmt::format("lib{}.dll.a", library),
                                fmt::format("{}.dll.a", library),
                                fmt::format("lib{}.a", library),
                                fmt::format("lib{}.lib", library),
                                fmt::format("{}.lib", library)};
    for (const auto& dir : search_dirs) {
        for (const auto& candidate : candidates) {
            if (is_file(dir / candidate)) { return dir / candidate; }
        }
    }
    return stdx::none;
}

auto find_runtime_need(const mingw_runtime&                   runtime,
                       gsl::span<const std::filesystem::path> inputs,
                       gsl::span<const std::string>           libraries,
                       gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<runtime_need> {
    std::vector<std::filesystem::path> archives;
    for (const auto& input : inputs) {
        if (input.extension() == ".a" || input.extension() == ".lib") {
            archives.emplace_back(input);
        }
    }
    for (const auto& library : libraries) {
        if (auto found{find_library_archive(library, search_dirs)}) {
            archives.emplace_back(std::move(*found));
        }
    }
    if (archives.empty()) { return stdx::none; }

    const auto defined{runtime_symbols(runtime)};
    for (const auto& archive : archives) {
        stdx::option<std::string> needed;
        each_object(archive, [&](const llvm::object::Binary& binary) {
            if (needed) { return; }
            each_symbol(binary, true, [&](std::string_view name) {
                if (!needed && defined.contains(name)) { needed = std::string{name}; }
            });
        });
        if (needed) { return runtime_need{archive, std::move(*needed)}; }
    }
    return stdx::none;
}

} // namespace ghoti::codegen
