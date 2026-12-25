#include "codegen/elf_dynamic.hh"

#include <algorithm>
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
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/ELF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

namespace ghoti::codegen {

namespace {

[[nodiscard]] auto is_file(const std::filesystem::path& path) -> bool {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

[[nodiscard]] auto is_shared_object(const std::filesystem::path& path) -> bool {
    llvm::file_magic magic;
    if (llvm::identify_magic(path.string(), magic)) { return false; }
    return magic == llvm::file_magic::elf_shared_object;
}

template <typename ELFT>
[[nodiscard]] auto interpreter_of(const llvm::object::ELFFile<ELFT>& file)
    -> stdx::option<std::string> {
    auto headers{file.program_headers()};
    if (!headers) {
        llvm::consumeError(headers.takeError());
        return stdx::none;
    }
    for (const auto& header : *headers) {
        if (header.p_type != llvm::ELF::PT_INTERP) { continue; }
        const auto p_offset{static_cast<usize>(header.p_offset)};
        const auto p_filesz{static_cast<usize>(header.p_filesz)};

        if (p_offset + p_filesz > file.getBufSize()) { return stdx::none; }
        const auto data{file.base() + p_offset};
        // The path ends at its terminating nul, which `p_filesz` counts
        std::string_view path{reinterpret_cast<const char*>(data), p_filesz};
        path = stdx::string::substr(path, 0, path.find('\0'));
        if (path.empty()) { return stdx::none; }
        return std::string{path};
    }
    return stdx::none;
}

// The names a shared object's `DT_NEEDED` entries load, read through its dynamic string table
template <typename ELFT>
[[nodiscard]] auto needed_of(const llvm::object::ELFFile<ELFT>& file) -> std::vector<std::string> {
    std::vector<std::string> names;
    auto                     entries{file.dynamicEntries()};
    if (!entries) {
        llvm::consumeError(entries.takeError());
        return names;
    }
    stdx::option<u64> table;
    for (const auto& entry : *entries) {
        if (entry.getTag() == llvm::ELF::DT_STRTAB) { table = entry.getPtr(); }
    }
    if (!table) { return names; }
    auto strings{file.toMappedAddr(*table)};
    if (!strings) {
        llvm::consumeError(strings.takeError());
        return names;
    }

    const auto room{static_cast<usize>(file.end() - *strings)};
    for (const auto& entry : *entries) {
        if (entry.getTag() != llvm::ELF::DT_NEEDED || entry.getVal() >= room) { continue; }
        const auto             offset{static_cast<usize>(entry.getVal())};
        const std::string_view name{reinterpret_cast<const char*>(*strings) + offset,
                                    room - offset};
        names.emplace_back(stdx::string::substr(name, 0, name.find('\0')));
    }
    return names;
}

// Whether a linked image has a `PT_TLS` segment, the template of its thread-locals
template <typename ELFT>
[[nodiscard]] auto has_tls_segment(const llvm::object::ELFFile<ELFT>& file) -> bool {
    auto headers{file.program_headers()};
    if (!headers) {
        llvm::consumeError(headers.takeError());
        return false;
    }
    return std::ranges::any_of(
        *headers, [](const auto& header) { return header.p_type == llvm::ELF::PT_TLS; });
}

// The dynamic linker the target's C library installs, where every distribution puts it
[[nodiscard]] auto standard_dynamic_linker(const llvm::Triple& triple)
    -> stdx::option<std::string> {
    if (triple.isAndroid()) {
        return std::string{triple.isArch64Bit() ? "/system/bin/linker64" : "/system/bin/linker"};
    }
    if (triple.isOSFreeBSD()) { return std::string{"/libexec/ld-elf.so.1"}; }
    if (!triple.isOSLinux()) { return stdx::none; }

    const bool hard_float{triple.getEnvironment() == llvm::Triple::GNUEABIHF ||
                          triple.getEnvironment() == llvm::Triple::MuslEABIHF};
    if (triple.isMusl()) {
        std::string arch;
        switch (triple.getArch()) {
        case llvm::Triple::x86:         arch = "i386"; break;
        case llvm::Triple::arm:
        case llvm::Triple::thumb:       arch = hard_float ? "armhf" : "arm"; break;
        case llvm::Triple::riscv32:
        case llvm::Triple::riscv64:
        case llvm::Triple::x86_64:
        case llvm::Triple::aarch64:
        case llvm::Triple::ppc64:
        case llvm::Triple::ppc64le:
        case llvm::Triple::loongarch64:
        case llvm::Triple::systemz:     arch = triple.getArchName().str(); break;
        default:                        return stdx::none;
        }
        return fmt::format("/lib/ld-musl-{}.so.1", arch);
    }

    switch (triple.getArch()) {
    case llvm::Triple::x86_64:
        return std::string{triple.isX32() ? "/libx32/ld-linux-x32.so.2"
                                          : "/lib64/ld-linux-x86-64.so.2"};
    case llvm::Triple::x86:        return std::string{"/lib/ld-linux.so.2"};
    case llvm::Triple::aarch64:    return std::string{"/lib/ld-linux-aarch64.so.1"};
    case llvm::Triple::aarch64_be: return std::string{"/lib/ld-linux-aarch64_be.so.1"};
    case llvm::Triple::arm:
    case llvm::Triple::thumb:
        return std::string{hard_float ? "/lib/ld-linux-armhf.so.3" : "/lib/ld-linux.so.3"};
    case llvm::Triple::riscv64:     return std::string{"/lib/ld-linux-riscv64-lp64d.so.1"};
    case llvm::Triple::riscv32:     return std::string{"/lib/ld-linux-riscv32-ilp32d.so.1"};
    case llvm::Triple::ppc64le:     return std::string{"/lib64/ld64.so.2"};
    case llvm::Triple::ppc64:       return std::string{"/lib64/ld64.so.1"};
    case llvm::Triple::loongarch64: return std::string{"/lib64/ld-linux-loongarch-lp64d.so.1"};
    case llvm::Triple::systemz:     return std::string{"/lib/ld64.so.1"};
    default:                        return stdx::none;
    }
}

} // namespace

auto find_elf_library(std::string_view library, gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<std::filesystem::path> {
    // `-l:name` names the file itself
    if (library.starts_with(':')) {
        library.remove_prefix(1);
        for (const auto& dir : search_dirs) {
            if (is_file(dir / library)) { return dir / library; }
        }
        return stdx::none;
    }

    // lld takes the first directory with either, and in it a shared object over an archive
    const std::array candidates{fmt::format("lib{}.so", library), fmt::format("lib{}.a", library)};
    for (const auto& dir : search_dirs) {
        for (const auto& candidate : candidates) {
            if (is_file(dir / candidate)) { return dir / candidate; }
        }
    }
    return stdx::none;
}

auto linked_shared_objects(gsl::span<const std::filesystem::path> inputs,
                           gsl::span<const std::string>           libraries,
                           gsl::span<const std::filesystem::path> search_dirs)
    -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> shared;
    for (const auto& input : inputs) {
        if (is_shared_object(input)) { shared.emplace_back(input); }
    }
    for (const auto& library : libraries) {
        auto found{find_elf_library(library, search_dirs)};
        if (found && is_shared_object(*found)) { shared.emplace_back(std::move(*found)); }
    }
    return shared;
}

auto needed_libraries(const std::filesystem::path& image) -> std::vector<std::string> {
    llvm::file_magic magic;
    if (llvm::identify_magic(image.string(), magic)) { return {}; }
    const bool linked{magic == llvm::file_magic::elf_shared_object ||
                      magic == llvm::file_magic::elf_executable};
    if (!linked) { return {}; }
    auto binary{llvm::object::ObjectFile::createObjectFile(image.string())};
    if (!binary) {
        llvm::consumeError(binary.takeError());
        return {};
    }
    const auto* object{binary->getBinary()};
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(object)}) {
        return needed_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64BEObjectFile>(object)}) {
        return needed_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32LEObjectFile>(object)}) {
        return needed_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32BEObjectFile>(object)}) {
        return needed_of(file->getELFFile());
    }
    return {};
}

auto keeps_thread_locals(const std::filesystem::path& image) -> bool {
    llvm::file_magic magic;
    if (llvm::identify_magic(image.string(), magic)) { return false; }
    if (magic != llvm::file_magic::elf_shared_object) { return false; }
    auto binary{llvm::object::ObjectFile::createObjectFile(image.string())};
    if (!binary) {
        llvm::consumeError(binary.takeError());
        return false;
    }
    const auto* object{binary->getBinary()};
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(object)}) {
        return has_tls_segment(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64BEObjectFile>(object)}) {
        return has_tls_segment(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32LEObjectFile>(object)}) {
        return has_tls_segment(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32BEObjectFile>(object)}) {
        return has_tls_segment(file->getELFFile());
    }
    return false;
}

auto is_c_library_name(std::string_view name) -> bool {
    // glibc's `libc.so.6`, musl's `libc.so` and `libc.musl-<arch>.so.1`, and a static `libc.a`
    return name == "libc.so" || name == "libc.a" || name.starts_with("libc.so.") ||
           name.starts_with("libc.musl-");
}

auto find_c_library_dependency(gsl::span<const std::filesystem::path> shared,
                               gsl::span<const std::filesystem::path> search_dirs)
    -> stdx::option<c_library_dependency> {
    struct pending {
        std::filesystem::path object;
        usize                 root;
    };
    std::vector<pending> queue;
    for (usize i{0}; i < shared.size(); ++i) { queue.emplace_back<pending>({shared[i], i}); }

    ankerl::unordered_dense::set<std::string> visited;
    for (usize at{0}; at < queue.size(); ++at) {
        const auto [object, root]{queue[at]};
        if (!visited.insert(object.lexically_normal().string()).second) { continue; }
        if (is_c_library_name(object.filename().string())) {
            return c_library_dependency{shared[root], object.filename().string()};
        }
        for (auto& name : needed_libraries(object)) {
            if (is_c_library_name(name)) {
                return c_library_dependency{shared[root], std::move(name)};
            }
            // A dependency is looked for beside the object that loads it, then where `-L` says
            std::vector<std::filesystem::path> dirs{object.parent_path()};
            dirs.insert(dirs.end(), search_dirs.begin(), search_dirs.end());
            for (const auto& dir : dirs) {
                if (is_file(dir / name)) {
                    queue.emplace_back<pending>({dir / name, root});
                    break;
                }
            }
        }
    }
    return stdx::none;
}

auto read_program_interpreter(const std::filesystem::path& elf, const llvm::Triple& triple)
    -> stdx::option<std::string> {
    auto binary{llvm::object::ObjectFile::createObjectFile(elf.string())};
    if (!binary) {
        llvm::consumeError(binary.takeError());
        return stdx::none;
    }
    const auto* object{binary->getBinary()};
    if (object->getArch() != triple.getArch()) { return stdx::none; }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(object)}) {
        return interpreter_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF64BEObjectFile>(object)}) {
        return interpreter_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32LEObjectFile>(object)}) {
        return interpreter_of(file->getELFFile());
    }
    if (const auto* file{llvm::dyn_cast<llvm::object::ELF32BEObjectFile>(object)}) {
        return interpreter_of(file->getELFFile());
    }
    return stdx::none;
}

auto dynamic_linker(const llvm::Triple& triple) -> stdx::option<std::string> {
    // The system's shared objects need its own loader, which NixOS keeps in the store
    if (is_native_target(triple)) {
        if (auto found{read_program_interpreter("/usr/bin/env", triple)}) { return found; }
    }
    return standard_dynamic_linker(triple);
}

auto is_native_target(const llvm::Triple& triple) -> bool {
    const llvm::Triple host{llvm::sys::getProcessTriple()};
    return host.getArch() == triple.getArch() && host.getOS() == triple.getOS();
}

} // namespace ghoti::codegen
