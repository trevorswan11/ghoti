#include "system_includes.hh"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/WindowsDriver/MSVCPaths.h>
#include <stdx/types.hh>

#include "ghoti/config.h"
#include "support/env.hh"

namespace ghoti::translate_c {

namespace {

// Adds `dir` when it is a directory that isn't listed yet
auto add_existing(std::vector<std::string>& out, const std::filesystem::path& dir) -> void {
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) { return; }
    auto text{dir.lexically_normal().string()};
    if (std::ranges::find(out, text) == out.end()) { out.emplace_back(std::move(text)); }
}

// The entries of a path list variable, split at `separator`
auto add_path_list(std::vector<std::string>& out, std::string_view list, char separator) -> void {
    while (!list.empty()) {
        const auto end{list.find(separator)};
        add_existing(out, std::filesystem::path{list.substr(0, end)});
        if (end == std::string_view::npos) { break; }
        list.remove_prefix(end + 1);
    }
}

// Visual Studio's and the Windows SDK's headers, as a developer prompt's `INCLUDE` lists them
auto add_msvc(std::vector<std::string>& out, const llvm::Triple& target) -> bool {
    const auto before{out.size()};
    if (const auto listed{get_env("INCLUDE")}) {
        add_path_list(out, *listed, ';');
        if (out.size() != before) { return true; }
    }

    auto&               vfs{*llvm::vfs::getRealFileSystem()};
    std::string         toolchain;
    llvm::ToolsetLayout layout{llvm::ToolsetLayout::OlderVS};
    if (llvm::findVCToolChainViaEnvironment(vfs, toolchain, layout) ||
        llvm::findVCToolChainViaSetupConfig(vfs, std::nullopt, toolchain, layout) ||
        llvm::findVCToolChainViaRegistry(toolchain, layout)) {
        add_existing(out,
                     llvm::getSubDirectoryPath(
                         llvm::SubDirectoryType::Include, layout, toolchain, target.getArch()));
    }
    // The C runtime's headers include the toolchain's, so they are no use without it
    if (out.size() == before) { return false; }

    std::string ucrt;
    std::string ucrt_version;
    if (llvm::getUniversalCRTSdkDir(
            vfs, std::nullopt, std::nullopt, std::nullopt, ucrt, ucrt_version)) {
        add_existing(out, std::filesystem::path{ucrt} / "Include" / ucrt_version / "ucrt");
    }

    std::string sdk;
    std::string include_version;
    std::string lib_version;
    i32         major{0};
    if (llvm::getWindowsSDKDir(vfs,
                               std::nullopt,
                               std::nullopt,
                               std::nullopt,
                               sdk,
                               major,
                               include_version,
                               lib_version)) {
        const auto base{std::filesystem::path{sdk} / "Include" / include_version};
        for (const auto part : {"shared", "um", "winrt"}) { add_existing(out, base / part); }
    }
    return true;
}

// An Apple SDK's headers, from `SDKROOT` or the default locations
auto add_darwin(std::vector<std::string>& out) -> void {
    if (const auto root{get_env("SDKROOT")}) {
        add_existing(out, std::filesystem::path{*root} / "usr" / "include");
    }
    add_existing(out, "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/include");
    add_existing(out, "/usr/local/include");
}

// A Linux C library's headers, the target's multiarch directory before the shared one
auto add_linux(std::vector<std::string>& out, const llvm::Triple& target) -> void {
    add_existing(out, "/usr/local/include");
    std::vector<std::string> arches{target.getArchName().str()};
    // Debian names every 32-bit x86 directory `i386`, whichever processor it builds for
    if (target.getArch() == llvm::Triple::x86 && arches.front() != "i386") {
        arches.emplace_back("i386");
    }
    for (const auto& arch : arches) {
        for (const auto environment : {"linux-gnu", "linux-musl"}) {
            add_existing(out, std::filesystem::path{"/usr/include"} / (arch + "-" + environment));
        }
    }
    add_existing(out, "/usr/include");
}

} // namespace

auto host_system_includes(const llvm::Triple& target) -> system_headers {
    system_headers out;
    // What a C compiler's own environment variables add, as GCC and clang read them
    if (const auto listed{get_env("C_INCLUDE_PATH")}) {
        add_path_list(out.dirs, *listed, GHOTI_WINDOWS ? ';' : ':');
    }

    // Another system's headers aren't on this machine unless the caller names them
    const llvm::Triple host{llvm::sys::getDefaultTargetTriple()};
    if (target.getOS() != host.getOS()) { return out; }
    if (target.isOSWindows()) {
        // Headers the caller listed are a C library already, MinGW's most likely
        if (out.dirs.empty()) { out.microsoft = add_msvc(out.dirs, target); }
    } else if (target.isOSDarwin()) {
        add_darwin(out.dirs);
    } else if (target.isOSLinux()) {
        add_linux(out.dirs, target);
    }
    return out;
}

} // namespace ghoti::translate_c
