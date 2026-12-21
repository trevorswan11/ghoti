#include "compiler/target/triple.hh"

#include <array>
#include <string>
#include <string_view>

#include <gsl/span>
#include <llvm/ADT/StringExtras.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::target {

namespace {

using namespace std::string_view_literals;

// Plain `char` is unsigned on ARM, RISC-V, PowerPC, and s390x, except where Apple and Windows
// keep it signed
[[nodiscard]] auto c_char_is_signed(const llvm::Triple& triple) noexcept -> bool {
    if (triple.isOSDarwin() || triple.isOSWindows()) { return true; }
    switch (triple.getArch()) {
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:
    case llvm::Triple::riscv32:
    case llvm::Triple::riscv64:
    case llvm::Triple::ppc:
    case llvm::Triple::ppc64:
    case llvm::Triple::ppc64le:
    case llvm::Triple::systemz:    return false;
    default:                       return true;
    }
}

// `long double` is x87's 80-bit format on x86 (but plain `double` under MSVC), `double` on Apple
// and Windows ARM and 32-bit ARM, and IEEE quad on the other 64-bit ABIs
[[nodiscard]] auto c_longdouble_width(const llvm::Triple& triple) noexcept -> u32 {
    switch (triple.getArch()) {
    case llvm::Triple::x86:
    case llvm::Triple::x86_64:      return triple.isWindowsMSVCEnvironment() ? 64U : 80U;
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:  return triple.isOSDarwin() || triple.isOSWindows() ? 64U : 128U;
    case llvm::Triple::riscv32:
    case llvm::Triple::riscv64:
    case llvm::Triple::wasm32:
    case llvm::Triple::wasm64:
    case llvm::Triple::loongarch64:
    case llvm::Triple::mips64:
    case llvm::Triple::mips64el:
    case llvm::Triple::ppc64:
    case llvm::Triple::ppc64le:
    case llvm::Triple::sparcv9:
    case llvm::Triple::systemz:     return 128U;
    default:                        return 64U;
    }
}

// The third part of a triple, for the operating systems ghoti has a name for
constexpr std::array TARGET_OS_NAMES{
    "linux"sv,
    "macos"sv,
    "ios"sv,
    "windows"sv,
    "freebsd"sv,
    "openbsd"sv,
    "netbsd"sv,
    "dragonfly"sv,
    "solaris"sv,
    "haiku"sv,
    "wasi"sv,
    "emscripten"sv,
    "uefi"sv,
    "none"sv,
};

// The fourth part of a triple, for the ABIs people build for
constexpr std::array TARGET_ABI_NAMES{
    "gnu"sv,
    "gnueabi"sv,
    "gnueabihf"sv,
    "musl"sv,
    "musleabi"sv,
    "musleabihf"sv,
    "msvc"sv,
    "android"sv,
    "eabi"sv,
    "eabihf"sv,
};

} // namespace

auto resolve_target_triple(stdx::option<std::string_view> triple_str) -> llvm::Triple {
    const bool is_explicit{triple_str && !triple_str->empty()};
    const auto raw_triple{is_explicit ? std::string{*triple_str}
                                      : llvm::sys::getDefaultTargetTriple()};

    llvm::Triple triple{llvm::Triple::normalize(raw_triple)};
    if (triple.isOSWindows()) {
        const bool explicit_msvc{is_explicit &&
                                 llvm::StringRef{*triple_str}.contains_insensitive("msvc")};
        if (!explicit_msvc && (triple.getEnvironment() == llvm::Triple::MSVC ||
                               triple.getEnvironment() == llvm::Triple::UnknownEnvironment)) {
            triple.setEnvironment(llvm::Triple::GNU);
        }
    }
    return triple;
}

// A stable, version-suffix-free OS token
auto normalized_target_os(const llvm::Triple& triple) -> std::string_view {
    switch (triple.getOS()) {
    case llvm::Triple::Darwin:
    case llvm::Triple::MacOSX:     return "macos";
    case llvm::Triple::IOS:        return "ios";
    case llvm::Triple::Linux:      return "linux";
    case llvm::Triple::Win32:      return "windows";
    case llvm::Triple::FreeBSD:    return "freebsd";
    case llvm::Triple::OpenBSD:    return "openbsd";
    case llvm::Triple::NetBSD:     return "netbsd";
    case llvm::Triple::DragonFly:  return "dragonfly";
    case llvm::Triple::Solaris:    return "solaris";
    case llvm::Triple::Haiku:      return "haiku";
    case llvm::Triple::WASI:       return "wasi";
    case llvm::Triple::Emscripten: return "emscripten";
    case llvm::Triple::UEFI:       return "uefi";
    case llvm::Triple::UnknownOS:  return "freestanding";
    default:                       return triple.getOSTypeName(triple.getOS());
    }
}

// Canonical LLVM arch name
auto normalized_target_arch(const llvm::Triple& triple) -> std::string_view {
    switch (triple.getArch()) {
    case llvm::Triple::x86_64:      return "x86_64";
    case llvm::Triple::x86:         return "x86";
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:  return "aarch64";
    case llvm::Triple::arm:
    case llvm::Triple::armeb:       return "arm";
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:     return "thumb";
    case llvm::Triple::riscv64:     return "riscv64";
    case llvm::Triple::riscv32:     return "riscv32";
    case llvm::Triple::wasm32:      return "wasm32";
    case llvm::Triple::wasm64:      return "wasm64";
    case llvm::Triple::ppc64:
    case llvm::Triple::ppc64le:     return "powerpc64";
    case llvm::Triple::ppc:
    case llvm::Triple::ppcle:       return "powerpc";
    case llvm::Triple::mips64:
    case llvm::Triple::mips64el:    return "mips64";
    case llvm::Triple::mips:
    case llvm::Triple::mipsel:      return "mips";
    case llvm::Triple::systemz:     return "s390x";
    case llvm::Triple::loongarch64: return "loongarch64";
    case llvm::Triple::sparcv9:     return "sparc64";
    case llvm::Triple::sparc:
    case llvm::Triple::sparcel:     return "sparc";
    default:                        return llvm::Triple::getArchTypeName(triple.getArch());
    }
}

auto normalized_target_abi(const llvm::Triple& triple) -> std::string_view {
    const auto env{triple.getEnvironment()};
    if (env == llvm::Triple::UnknownEnvironment) { return "none"; }
    // The canonical name drops a version suffix (`android24`); normalizing already turned Arm's
    // `androideabi` into `android`
    return llvm::Triple::getEnvironmentTypeName(env);
}

auto normalized_target_family(const llvm::Triple& triple) -> std::string_view {
    if (triple.isOSWindows()) { return "windows"; }
    if (triple.isWasm()) { return "wasm"; }
    switch (triple.getOS()) {
    case llvm::Triple::Darwin:
    case llvm::Triple::MacOSX:
    case llvm::Triple::IOS:
    case llvm::Triple::Linux:
    case llvm::Triple::FreeBSD:
    case llvm::Triple::OpenBSD:
    case llvm::Triple::NetBSD:
    case llvm::Triple::DragonFly:
    case llvm::Triple::Solaris:
    case llvm::Triple::Haiku:
    case llvm::Triple::AIX:       return "unix";
    default:                      return "other";
    }
}

auto normalized_target_endian(const llvm::Triple& triple) -> std::string_view {
    return triple.isLittleEndian() ? "little" : "big";
}

auto normalized_target_ptr_bits(const llvm::Triple& triple) -> u32 {
    if (triple.isArch64Bit()) { return 64U; }
    if (triple.isArch16Bit()) { return 16U; }
    return 32U;
}

auto target_facts::resolve(const llvm::Triple& triple) noexcept -> target_facts {
    return target_facts{
        .os       = normalized_target_os(triple),
        .arch     = normalized_target_arch(triple),
        .abi      = normalized_target_abi(triple),
        .family   = normalized_target_family(triple),
        .endian   = normalized_target_endian(triple),
        .ptr_bits = normalized_target_ptr_bits(triple),
        // `long` is 64-bit only on LP64 (64-bit, non-Windows) targets
        .c_long_bits       = triple.isOSWindows() || triple.isArch32Bit() ? 32U : 64U,
        .c_char_signed     = c_char_is_signed(triple),
        .c_longdouble_bits = c_longdouble_width(triple),
    };
}

auto target_facts::resolve(stdx::option<std::string_view> triple_str) -> target_facts {
    return resolve(resolve_target_triple(triple_str));
}

auto target_os_names() -> gsl::span<const std::string_view> { return TARGET_OS_NAMES; }

auto common_triples() -> gsl::span<const std::string_view> {
    static constexpr std::array triples{
        "x86_64-unknown-linux-gnu"sv,
        "x86_64-unknown-linux-musl"sv,
        "aarch64-unknown-linux-gnu"sv,
        "aarch64-unknown-linux-musl"sv,
        "i686-unknown-linux-gnu"sv,
        "armv7-unknown-linux-gnueabihf"sv,
        "riscv64-unknown-linux-gnu"sv,
        "riscv32-unknown-linux-gnu"sv,
        "powerpc64le-unknown-linux-gnu"sv,
        "loongarch64-unknown-linux-gnu"sv,
        "x86_64-w64-windows-gnu"sv,
        "x86_64-pc-windows-msvc"sv,
        "aarch64-pc-windows-msvc"sv,
        "i686-w64-windows-gnu"sv,
        "i686-pc-windows-msvc"sv,
        "x86_64-apple-macos"sv,
        "arm64-apple-macos"sv,
        "x86_64-unknown-freebsd"sv,
        "aarch64-unknown-freebsd"sv,
        "wasm32-unknown-unknown"sv,
        "wasm32-unknown-wasi"sv,
        "riscv64-unknown-elf"sv,
        "riscv32-unknown-elf"sv,
        "thumbv7em-none-eabihf"sv,
    };
    return triples;
}

auto target_abi_names() -> gsl::span<const std::string_view> { return TARGET_ABI_NAMES; }

auto host_triple() -> std::string { return resolve_target_triple().str(); }

} // namespace ghoti::target
