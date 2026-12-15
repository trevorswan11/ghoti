#include "compiler/codegen/target.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/BinaryFormat/COFF.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DiagnosticHandler.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/ARMTargetParser.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/fixed/vector.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/opt_level.hh"
#include "support/string_utils.hh"

namespace ghoti::codegen {

auto to_llvm_codegen_opt_level(opt_level level) noexcept -> llvm::CodeGenOptLevel {
    switch (level) {
    case opt_level::O0: return llvm::CodeGenOptLevel::None;
    case opt_level::O1: return llvm::CodeGenOptLevel::Less;
    case opt_level::O2: return llvm::CodeGenOptLevel::Default;
    case opt_level::O3: return llvm::CodeGenOptLevel::Aggressive;
    case opt_level::Os: return llvm::CodeGenOptLevel::Default;
    case opt_level::Oz: return llvm::CodeGenOptLevel::Default;
    default:            return llvm::CodeGenOptLevel::None;
    }
}

namespace {

auto to_llvm_reloc_model(reloc_model model) noexcept -> llvm::Reloc::Model {
    switch (model) {
    case reloc_model::STATIC:         return llvm::Reloc::Static;
    case reloc_model::PIC_:           return llvm::Reloc::PIC_;
    case reloc_model::DYNAMIC_NO_PIC: return llvm::Reloc::DynamicNoPIC;
    case reloc_model::ROPI:           return llvm::Reloc::ROPI;
    case reloc_model::RWPI:           return llvm::Reloc::RWPI;
    case reloc_model::ROPI_RWPI:      return llvm::Reloc::ROPI_RWPI;
    }
}

auto to_llvm_code_model(code_model model) noexcept -> llvm::CodeModel::Model {
    switch (model) {
    case code_model::TINY:   return llvm::CodeModel::Tiny;
    case code_model::SMALL:  return llvm::CodeModel::Small;
    case code_model::KERNEL: return llvm::CodeModel::Kernel;
    case code_model::MEDIUM: return llvm::CodeModel::Medium;
    case code_model::LARGE:  return llvm::CodeModel::Large;
    }
}

// Collects backend errors for the lifetime of the guard
class emission_diagnostics {
  public:
    explicit emission_diagnostics(llvm::LLVMContext& context)
        : context_{context}, previous_{context.getDiagnosticHandler()} {
        auto handler{stdx::make_nullable_box<llvm::DiagnosticHandler>(&errors_)};
        handler->DiagHandlerCallback = &collect;
        context_.setDiagnosticHandler(std::move(handler));
    }
    ~emission_diagnostics() { context_.setDiagnosticHandler(std::move(previous_)); }
    MAKE_PINNED(emission_diagnostics);

    [[nodiscard]] auto first_error() const -> stdx::option<std::string> {
        if (errors_.empty()) { return stdx::none; }
        return errors_.front();
    }

  private:
    static auto collect(const llvm::DiagnosticInfo* info, void* context) -> void {
        if (info->getSeverity() != llvm::DS_Error) { return; }
        std::string                       message;
        llvm::raw_string_ostream          os{message};
        llvm::DiagnosticPrinterRawOStream printer{os};
        info->print(printer);
        static_cast<std::vector<std::string>*>(context)->emplace_back(
            with_asm_location(*info, std::move(message)));
    }

    // The lowering packs an `asm` block's line/column into its `srcloc` cookie
    [[nodiscard]] static auto with_asm_location(const llvm::DiagnosticInfo& info,
                                                std::string message) -> std::string {
        const auto* src_mgr{llvm::dyn_cast<llvm::DiagnosticInfoSrcMgr>(&info)};
        if (!src_mgr || src_mgr->getLocCookie() == 0) { return message; }
        const auto cookie{src_mgr->getLocCookie()};
        return fmt::format("{}:{}:{}: in inline assembly: {}",
                           src_mgr->getModuleName(),
                           (cookie >> 32U) + 1,
                           (cookie & 0xFFFFFFFFU) + 1,
                           message);
    }

  private:
    llvm::LLVMContext&                          context_;
    stdx::nullable_box<llvm::DiagnosticHandler> previous_;
    std::vector<std::string>                    errors_;
};

} // namespace

auto initialize_all_targets() noexcept -> void {
    // All of these are able to be called more than once
    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargets();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
    llvm::InitializeAllAsmPrinters();
}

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

auto coff_machine(const llvm::Triple& triple) -> u16 {
    switch (triple.getArch()) {
    case llvm::Triple::x86:     return llvm::COFF::IMAGE_FILE_MACHINE_I386;
    case llvm::Triple::aarch64: return llvm::COFF::IMAGE_FILE_MACHINE_ARM64;
    case llvm::Triple::arm:
    case llvm::Triple::thumb:   return llvm::COFF::IMAGE_FILE_MACHINE_ARMNT;
    default:                    return llvm::COFF::IMAGE_FILE_MACHINE_AMD64;
    }
}

namespace {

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

// Scratch context for asking a data layout about scalar types, which need a context to exist
[[nodiscard]] auto dl_context() -> llvm::LLVMContext& {
    thread_local llvm::LLVMContext ctx;
    return ctx;
}

} // namespace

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

auto type_layout::vector_align(u64 bits) const noexcept -> usize {
    for (usize k{0}; k < vector_aligns.size(); ++k) {
        if (bits == (u64{8} << k)) { return vector_aligns[k]; }
    }
    return static_cast<usize>(std::bit_ceil(std::max<u64>((bits + 7) / 8, 1)));
}

auto type_layout::vector_size(u64 bits) const noexcept -> usize {
    const auto align{vector_align(bits)};
    return static_cast<usize>(((bits + 7) / 8 + align - 1) / align * align);
}

auto type_layout::resolve(const llvm::DataLayout& dl) -> type_layout {
    auto&                 ctx{dl_context()};
    std::array<usize, 11> vector_aligns{};
    for (usize k{0}; k < vector_aligns.size(); ++k) {
        auto* bytes{llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 1U << k)};
        vector_aligns[k] = static_cast<usize>(dl.getABITypeAlign(bytes).value());
    }
    return type_layout{
        .ptr_bytes = dl.getPointerSize(),
        .i64_align = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getInt64Ty(ctx)).value()),
        .f64_align = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getDoubleTy(ctx)).value()),
        .f80_size =
            static_cast<usize>(dl.getTypeAllocSize(llvm::Type::getX86_FP80Ty(ctx)).getFixedValue()),
        .f80_align = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getX86_FP80Ty(ctx)).value()),
        .vector_aligns = vector_aligns,
    };
}

auto type_layout::resolve(const llvm::Triple& triple) -> type_layout {
    return resolve(llvm::DataLayout{triple.computeDataLayout()});
}

auto type_layout::resolve(stdx::option<std::string_view> triple_str) -> type_layout {
    return resolve(resolve_target_triple(triple_str));
}

auto can_emit_freestanding_entry(const llvm::Triple& triple) -> bool {
    // Every non-Linux target links a crt that provides the process entry point.
    if (!triple.isOSLinux()) { return true; }
    switch (triple.getArch()) {
    case llvm::Triple::x86_64:
    case llvm::Triple::aarch64:
    case llvm::Triple::riscv64:
    case llvm::Triple::riscv32:
    case llvm::Triple::arm:
    case llvm::Triple::thumb:
    case llvm::Triple::loongarch64: return true;
    default:                        return false;
    }
}

auto get_default_output_extension(output_type type, stdx::option<std::string_view> triple_str)
    -> std::string_view {
    const auto triple{resolve_target_triple(triple_str)};
    switch (type) {
    case output_type::OBJECT:
        if (triple.isOSWindows() && !triple.isWindowsGNUEnvironment()) { return ".obj"; }
        return ".o";
    case output_type::EXECUTABLE:
        if (triple.isOSWindows()) { return ".exe"; }
        if (triple.isWasm()) { return ".wasm"; }
        return "";
    case output_type::STATIC_LIBRARY:
        if (triple.isOSWindows() && !triple.isWindowsGNUEnvironment()) { return ".lib"; }
        return ".a";
    case output_type::DYNAMIC_LIBRARY:
        if (triple.isOSDarwin()) { return ".dylib"; }
        if (triple.isOSWindows()) { return ".dll"; }
        return ".so";
    default: return "";
    }
}

namespace {

struct machine_baseline {
    std::string      cpu;
    std::string      features;
    std::string_view abi;
};

// What `generic` means per target: the baseline its OS ABI already assumes. A requested feature
// comes after the defaults, so `-cx16` still turns one off
// The build machine's model and every feature it has as `+name` / `-name`, then `requested`
[[nodiscard]] auto native_baseline(std::string_view requested) -> machine_baseline {
    std::string features;
    for (const auto& [name, enabled] : llvm::sys::getHostCPUFeatures()) {
        if (!features.empty()) { features += ','; }
        features += fmt::format("{}{}", enabled ? '+' : '-', name.str());
    }
    if (!requested.empty()) { features += fmt::format(",{}", requested); }
    return {llvm::sys::getHostCPUName().str(), std::move(features), {}};
}

// The FPU a hard-float ARM ABI assumes: an unversioned triple is the armhf distros' ARMv7-A with
// VFPv3-D16 and no NEON, a v7 or later one VFPv3-D16, and an older one (ARMv6 Raspbian) VFPv2
[[nodiscard]] auto arm_hard_float_defaults(const llvm::Triple& triple) -> std::string_view {
    const auto version{llvm::ARM::parseArchVersion(triple.getArchName())};
    if (version == 0) { return "+armv7-a,+vfp3d16,-neon,-d32"; }
    return version >= 7 ? "+vfp3d16" : "+vfp2";
}

[[nodiscard]] auto machine_baseline_for(const llvm::Triple& triple, const target_options& options)
    -> machine_baseline {
    if (options.cpu == "native") {
        auto native{native_baseline(options.features)};
        if (triple.isRISCV() && triple.isOSLinux()) {
            native.abi = triple.isRISCV64() ? "lp64d" : "ilp32d";
        }
        return native;
    }
    machine_baseline base{options.cpu, options.features, {}};
    if (options.cpu != "generic") { return base; }
    const auto with_defaults{[&](std::string_view defaults) {
        return options.features.empty() ? std::string{defaults}
                                        : fmt::format("{},{}", defaults, options.features);
    }};
    switch (triple.getArch()) {
    // Every x86-64 OS ghoti targets requires `cmpxchg16b`, so 128-bit atomics are native
    case llvm::Triple::x86_64:  base.features = with_defaults("+cx16"); break;
    // RISC-V Linux is RV64GC/RV32GC with the hard-float ABI that its libc is built for
    case llvm::Triple::riscv64:
    case llvm::Triple::riscv32:
        if (!triple.isOSLinux()) { break; }
        base.cpu      = triple.isRISCV64() ? "generic-rv64" : "generic-rv32";
        base.features = with_defaults("+m,+a,+f,+d,+c");
        base.abi      = triple.isRISCV64() ? "lp64d" : "ilp32d";
        break;
    // A hard-float ABI passes floats in VFP registers, which a bare `arm` triple's ARMv4 lacks
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:
        if (!triple.isHardFloatABI()) { break; }
        base.features = with_defaults(arm_hard_float_defaults(triple));
        break;
    default: break;
    }
    return base;
}

[[nodiscard]] auto lookup_target(const llvm::Triple& triple)
    -> stdx::result<const llvm::Target*, diagnostic> {
    std::string error;
    const auto* target{llvm::TargetRegistry::lookupTarget(triple, error)};
    if (target == nullptr) {
        return make_codegen_err(
            fmt::format("Unable to find target for triple '{}': {}", triple.str(), error),
            error::TARGET_LOOKUP_FAILED);
    }
    return target;
}

[[nodiscard]] auto make_subtarget_info(const llvm::Target& target,
                                       const llvm::Triple& triple,
                                       std::string_view    cpu,
                                       std::string_view    features)
    -> stdx::box<llvm::MCSubtargetInfo> {
    return stdx::box<llvm::MCSubtargetInfo>{target.createMCSubtargetInfo(triple, cpu, features)};
}

// LLVM only warns about an unknown CPU or feature and carries on without it; ghoti rejects them
[[nodiscard]] auto check_cpu_request(const llvm::Target&   target,
                                     const llvm::Triple&   triple,
                                     const target_options& options)
    -> stdx::result<void, diagnostic> {
    if (options.cpu == "native") {
        const llvm::Triple host{llvm::sys::getProcessTriple()};
        if (host.getArch() != triple.getArch()) {
            return make_codegen_err(fmt::format("'--cpu native' describes this machine ({}), which "
                                                "can't run code for '{}'; name a CPU instead",
                                                host.getArchName().str(),
                                                triple.str()),
                                    error::UNKNOWN_CPU);
        }
    }

    const auto info{make_subtarget_info(target, triple, "", "")};
    if (options.cpu != "generic" && options.cpu != "native" &&
        !info->isCPUStringValid(options.cpu)) {
        return make_codegen_err(
            fmt::format("Unknown CPU '{}' for '{}'", options.cpu, triple.getArchName().str()),
            error::UNKNOWN_CPU);
    }

    const auto known{info->getAllProcessorFeatures()};
    for (auto feature : llvm::split(llvm::StringRef{options.features}, ',')) {
        feature = feature.trim();
        if (feature.empty()) { continue; }
        if (feature.front() == '+' || feature.front() == '-') { feature = feature.drop_front(); }
        const bool exists{std::ranges::any_of(
            known, [&](const llvm::SubtargetFeatureKV& kv) { return feature == kv.key(); })};
        if (!exists) {
            return make_codegen_err(fmt::format("Unknown CPU feature '{}' for '{}'",
                                                feature.str(),
                                                triple.getArchName().str()),
                                    error::UNKNOWN_CPU);
        }
    }
    return {};
}

struct family_spec {
    std::string_view name;
    std::string_view probe_triple;
};

constexpr std::array family_specs{
    family_spec{"x86", "x86_64-unknown-unknown"},
    family_spec{"aarch64", "aarch64-unknown-unknown"},
    family_spec{"arm", "arm-unknown-unknown"},
    family_spec{"riscv", "riscv64-unknown-unknown"},
    family_spec{"wasm", "wasm32-unknown-unknown"},
    family_spec{"powerpc", "powerpc64-unknown-unknown"},
    family_spec{"mips", "mips64-unknown-unknown"},
    family_spec{"s390x", "s390x-unknown-unknown"},
    family_spec{"loongarch", "loongarch64-unknown-unknown"},
    family_spec{"sparc", "sparc64-unknown-unknown"},
};

[[nodiscard]] auto family_name_of(const llvm::Triple& triple) -> stdx::option<std::string_view> {
    switch (triple.getArch()) {
    case llvm::Triple::x86:
    case llvm::Triple::x86_64:      return "x86";
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:  return "aarch64";
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:     return "arm";
    case llvm::Triple::riscv32:
    case llvm::Triple::riscv64:     return "riscv";
    case llvm::Triple::wasm32:
    case llvm::Triple::wasm64:      return "wasm";
    case llvm::Triple::ppc:
    case llvm::Triple::ppcle:
    case llvm::Triple::ppc64:
    case llvm::Triple::ppc64le:     return "powerpc";
    case llvm::Triple::mips:
    case llvm::Triple::mipsel:
    case llvm::Triple::mips64:
    case llvm::Triple::mips64el:    return "mips";
    case llvm::Triple::systemz:     return "s390x";
    case llvm::Triple::loongarch32:
    case llvm::Triple::loongarch64: return "loongarch";
    case llvm::Triple::sparc:
    case llvm::Triple::sparcel:
    case llvm::Triple::sparcv9:     return "sparc";
    default:                        return stdx::none;
    }
}

// `sse4.2` -> `sse4_2`, `fp-armv8` -> `fp_armv8`; a clash keeps LLVM's spelling
[[nodiscard]] auto ghoti_feature_names(const std::vector<std::string>& llvm_names)
    -> std::vector<std::string> {
    std::vector<std::string> names;
    names.reserve(llvm_names.size());
    for (const auto& llvm_name : llvm_names) {
        std::string name{llvm_name};
        std::ranges::replace(name, '-', '_');
        std::ranges::replace(name, '.', '_');
        if (std::ranges::contains(names, name)) { name = llvm_name; }
        names.emplace_back(std::move(name));
    }
    return names;
}

// Built on first use, one family at a time: a compilation usually needs only its target's
[[nodiscard]] auto build_family(const family_spec& spec) -> stdx::option<cpu_feature_family> {
    initialize_all_targets();
    const llvm::Triple triple{std::string{spec.probe_triple}};
    auto               target{lookup_target(triple)};
    if (!target) { return stdx::none; }
    const auto               info{make_subtarget_info(**target, triple, "", "")};
    std::vector<std::string> llvm_names;
    std::vector<std::string> descriptions;
    for (const auto& kv : info->getAllProcessorFeatures()) {
        llvm_names.emplace_back(kv.key());
        descriptions.emplace_back(kv.desc());
    }
    if (llvm_names.empty()) { return stdx::none; }
    auto ghoti_names{ghoti_feature_names(llvm_names)};
    return cpu_feature_family{
        .name         = spec.name,
        .llvm_names   = std::move(llvm_names),
        .ghoti_names  = std::move(ghoti_names),
        .descriptions = std::move(descriptions),
    };
}

struct family_cache {
    std::mutex                                                                      mutex;
    std::array<stdx::option<stdx::option<cpu_feature_family>>, family_specs.size()> slots;
};

[[nodiscard]] auto cached_family(usize index) -> stdx::option<const cpu_feature_family&> {
    static family_cache    cache;
    const std::scoped_lock lock{cache.mutex};
    auto&                  slot{cache.slots[index]};
    if (!slot) { slot.emplace(build_family(family_specs[index])); }
    if (!*slot) { return stdx::none; }
    return **slot;
}

} // namespace

auto cpu_feature_families()
    -> stdx::fixed::vector<gsl::not_null<const cpu_feature_family*>, family_specs.size()> {
    stdx::fixed::vector<gsl::not_null<const cpu_feature_family*>, family_specs.size()> out;
    for (usize i{0}; i < family_specs.size(); ++i) {
        if (const auto family{cached_family(i)}) { out.emplace_back(family.get()); }
    }
    return out;
}

auto cpu_feature_family_of(const llvm::Triple& triple) -> stdx::option<const cpu_feature_family&> {
    const auto name{family_name_of(triple)};
    if (!name) { return stdx::none; }
    for (usize i{0}; i < family_specs.size(); ++i) {
        if (family_specs[i].name == *name) { return cached_family(i); }
    }
    return stdx::none;
}

auto resolve_target_cpu(const target_options& options) -> stdx::result<target_cpu, diagnostic> {
    PROFILE_FUNCTION();
    initialize_all_targets();
    const auto triple{resolve_target_triple(options.triple_str)};
    const auto target{TRY(lookup_target(triple))};
    TRY(check_cpu_request(*target, triple, options));

    const auto baseline{machine_baseline_for(triple, options)};
    const auto info{make_subtarget_info(*target, triple, baseline.cpu, baseline.features)};
    target_cpu cpu{.model = baseline.cpu, .enabled = {}, .family = stdx::none};
    const auto family{cpu_feature_family_of(triple)};
    if (!family) { return cpu; }
    cpu.family.emplace(family->name);

    const auto& bits{info->getFeatureBits()};
    for (const auto& kv : info->getAllProcessorFeatures()) {
        if (!bits.test(kv.Value)) { continue; }
        const auto at{std::ranges::find(family->llvm_names, std::string_view{kv.key()})};
        if (at == family->llvm_names.end()) { continue; }
        cpu.enabled.emplace_back(
            family->ghoti_names[static_cast<usize>(at - family->llvm_names.begin())]);
    }
    return cpu;
}

auto available_archs() -> std::vector<target_arch> {
    initialize_all_targets();
    std::vector<target_arch> archs;
    for (u32 raw{llvm::Triple::UnknownArch + 1}; raw <= llvm::Triple::LastArchType; ++raw) {
        const auto name{llvm::Triple::getArchTypeName(static_cast<llvm::Triple::ArchType>(raw))};
        const llvm::Triple triple{name, "unknown", "unknown"};
        std::string        error;
        const auto*        target{llvm::TargetRegistry::lookupTarget(triple, error)};
        if (target == nullptr) { continue; }
        archs.emplace_back(name.str(), target->getShortDescription());
    }
    return archs;
}

namespace {

using namespace std::string_view_literals;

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

// What a triple's last part may be when it names an object format instead of an ABI
constexpr std::array OBJECT_FORMAT_NAMES{
    "elf"sv,
    "coff"sv,
    "macho"sv,
    "wasm"sv,
    "xcoff"sv,
    "goff"sv,
    "spirv"sv,
    "dxcontainer"sv,
};

// The candidate closest to `written`, when it is close enough to be a slip of the hand
template <typename Names>
[[nodiscard]] auto closest_name(std::string_view written, const Names& candidates)
    -> stdx::option<std::string> {
    stdx::option<std::string> best;
    usize                     best_distance{3};
    for (const auto& candidate : candidates) {
        const std::string_view name{candidate};
        const auto             distance{string_utils::edit_distance(written, name)};
        if (distance < best_distance) {
            best_distance = distance;
            best.emplace(name);
        }
    }
    return best;
}

[[nodiscard]] auto with_suggestion(std::string message, const stdx::option<std::string>& closest)
    -> std::string {
    return closest ? fmt::format("{}; did you mean '{}'?", message, *closest) : message;
}

// Every name LLVM reads as an operating system or as an ABI
[[nodiscard]] auto parsed_os_names() -> std::vector<std::string> {
    std::vector<std::string> names;
    for (u32 raw{llvm::Triple::UnknownOS + 1}; raw <= llvm::Triple::LastOSType; ++raw) {
        names.emplace_back(llvm::Triple::getOSTypeName(static_cast<llvm::Triple::OSType>(raw)));
    }
    for (const auto name : TARGET_OS_NAMES) { names.emplace_back(name); }
    return names;
}

[[nodiscard]] auto parsed_abi_names() -> std::vector<std::string> {
    std::vector<std::string> names;
    for (u32 raw{llvm::Triple::UnknownEnvironment + 1}; raw <= llvm::Triple::LastEnvironmentType;
         ++raw) {
        names.emplace_back(
            llvm::Triple::getEnvironmentTypeName(static_cast<llvm::Triple::EnvironmentType>(raw)));
    }
    return names;
}

} // namespace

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

auto unsupported_target(std::string_view triple_str) -> stdx::option<std::string> {
    initialize_all_targets();
    const auto  triple{resolve_target_triple(triple_str)};
    std::string error;
    if (llvm::TargetRegistry::lookupTarget(triple, error) == nullptr) {
        if (triple.getArch() != llvm::Triple::UnknownArch) {
            return fmt::format("this compiler has no '{}' backend, which target '{}' needs",
                               triple.getArchName().str(),
                               triple_str);
        }
        std::vector<std::string> archs;
        for (auto& arch : available_archs()) { archs.emplace_back(std::move(arch.name)); }
        const auto written{triple_str.substr(0, triple_str.find('-'))};
        return with_suggestion(
            fmt::format("unknown architecture '{}' in target '{}'", written, triple_str),
            closest_name(written, archs));
    }

    // LLVM reads a part it doesn't know as nothing at all, and builds for no system in particular
    const auto os{std::string_view{triple.getOSName()}};
    if (triple.getOS() == llvm::Triple::UnknownOS && !os.empty() && os != "unknown" &&
        os != "none") {
        return with_suggestion(
            fmt::format("unknown operating system '{}' in target '{}'", os, triple_str),
            closest_name(os, parsed_os_names()));
    }
    // A misspelt system in a triple with no vendor is read as the vendor, which may be any word
    const auto vendor{std::string_view{triple.getVendorName()}};
    if (triple.getOS() == llvm::Triple::UnknownOS && (os.empty() || os == "unknown") &&
        triple.getVendor() == llvm::Triple::UnknownVendor && !vendor.empty() &&
        vendor != "unknown") {
        if (const auto meant{closest_name(vendor, parsed_os_names())}) {
            return fmt::format("unknown operating system '{}' in target '{}'; did you mean '{}'?",
                               vendor,
                               triple_str,
                               *meant);
        }
    }
    const auto abi{std::string_view{triple.getEnvironmentName()}};
    if (triple.getEnvironment() == llvm::Triple::UnknownEnvironment && !abi.empty() &&
        abi != "unknown" && !std::ranges::contains(OBJECT_FORMAT_NAMES, abi)) {
        return with_suggestion(fmt::format("unknown ABI '{}' in target '{}'", abi, triple_str),
                               closest_name(abi, parsed_abi_names()));
    }
    return stdx::none;
}

auto host_triple() -> std::string { return resolve_target_triple().str(); }

auto llvm_version() -> std::string_view { return LLVM_VERSION_STRING; }

auto cpu_models_of(stdx::option<std::string_view> triple_str)
    -> stdx::result<std::vector<cpu_entry>, diagnostic> {
    initialize_all_targets();
    const auto triple{resolve_target_triple(triple_str)};
    const auto target{TRY(lookup_target(triple))};
    const auto info{make_subtarget_info(*target, triple, "", "")};

    std::vector<cpu_entry> models;
    for (const auto& kv : info->getAllProcessorDescriptions()) {
        models.emplace_back(kv.key(), "");
    }
    std::ranges::sort(models, {}, &cpu_entry::name);
    return models;
}

auto cpu_features_of(stdx::option<std::string_view> triple_str)
    -> stdx::result<std::vector<cpu_entry>, diagnostic> {
    initialize_all_targets();
    const auto triple{resolve_target_triple(triple_str)};
    const auto target{TRY(lookup_target(triple))};
    const auto info{make_subtarget_info(*target, triple, "", "")};

    std::vector<cpu_entry> features;
    for (const auto& kv : info->getAllProcessorFeatures()) {
        features.emplace_back(kv.key(), kv.desc());
    }
    std::ranges::sort(features, {}, &cpu_entry::name);
    return features;
}

auto create_target_machine(const target_options& options)
    -> stdx::result<stdx::box<llvm::TargetMachine>, diagnostic> {
    PROFILE_FUNCTION();
    initialize_all_targets();

    const auto triple{resolve_target_triple(options.triple_str)};
    const auto target{TRY(lookup_target(triple))};
    TRY(check_cpu_request(*target, triple, options));

    const auto          baseline{machine_baseline_for(triple, options)};
    llvm::TargetOptions target_opts;
    target_opts.MCOptions.ABIName = baseline.abi;
    // One section per function/global so the linker's dead-strip can work its magic
    target_opts.FunctionSections = true;
    target_opts.DataSections     = true;
    const auto codegen_opt_level{to_llvm_codegen_opt_level(options.level)};

    stdx::option<llvm::Reloc::Model> reloc;
    if (options.reloc) { reloc.emplace(to_llvm_reloc_model(*options.reloc)); }

    stdx::option<llvm::CodeModel::Model> code;
    if (options.code) { code.emplace(to_llvm_code_model(*options.code)); }

    auto target_machine{target->createTargetMachine(
        triple, baseline.cpu, baseline.features, target_opts, reloc, code, codegen_opt_level)};

    if (!target_machine) {
        return make_codegen_err(
            fmt::format("Failed to create target machine for triple '{}'", triple.str()),
            error::TARGET_MACHINE_CREATION_FAILED);
    }

    // TODO: This is an LLVM bug for AArch64 at -O0 (global isel turned on by default there).
    // This disagrees with SelectionDAG  on where a call's small stack arguments go on Darwin,
    // resulting in illegal instructions being emitted during codegen
    target_machine->setGlobalISel(false);

    return stdx::box<llvm::TargetMachine>{target_machine};
}

namespace {

// The ABI name the RISC-V backend uses, which without an explicit one follows the widest float
// extension the machine has
[[nodiscard]] auto riscv_abi_name(const llvm::TargetMachine& machine) -> std::string {
    const auto requested{machine.Options.MCOptions.getABIName()};
    if (!requested.empty()) { return requested.str(); }
    const std::string base{machine.getTargetTriple().isRISCV64() ? "lp64" : "ilp32"};
    const auto&       info{machine.getMCSubtargetInfo()};
    for (const auto* extension : {"e", "d", "f"}) {
        if (info.checkFeatures(fmt::format("+{}", extension))) { return base + extension; }
    }
    return base;
}

// AArch64's FastISel takes `sext`/`zext` of a `signext`/`zeroext` argument to 64 bits as a
// no-op, but the ABI only extends a narrow argument to 32 bits, so a negative `i8` reaches the
// top half as zeros. Widening through `i32` first keeps the 32-bit step its shortcut gets
// right and leaves the 32-to-64 bit step a real extend
//
// TODO: This smells like an LLVM bug?
auto widen_extended_arguments_in_two(llvm::Module& module, const llvm::TargetMachine& machine)
    -> void {
    if (!machine.getTargetTriple().isAArch64() ||
        machine.getOptLevel() != llvm::CodeGenOptLevel::None) {
        return;
    }
    auto* i32_ty{llvm::Type::getInt32Ty(module.getContext())};
    for (auto& fn : module) {
        for (auto& arg : fn.args()) {
            const bool sext{arg.hasSExtAttr()};
            if ((!sext && !arg.hasZExtAttr()) || !arg.getType()->isIntegerTy() ||
                arg.getType()->getIntegerBitWidth() >= 32) {
                continue;
            }
            for (auto* user : llvm::make_early_inc_range(arg.users())) {
                auto* cast{llvm::dyn_cast<llvm::CastInst>(user)};
                if (!cast || !cast->getType()->isIntegerTy(64) ||
                    cast->getOpcode() !=
                        (sext ? llvm::Instruction::SExt : llvm::Instruction::ZExt)) {
                    continue;
                }
                auto* narrow{llvm::CastInst::Create(
                    cast->getOpcode(), &arg, i32_ty, "", cast->getIterator())};
                cast->setOperand(0, narrow);
            }
        }
    }
}

} // namespace

auto configure_module_for_target(llvm::Module& module, const llvm::TargetMachine& machine) -> void {
    module.setDataLayout(machine.createDataLayout());
    module.setTargetTriple(machine.getTargetTriple());
    if (machine.getTargetTriple().isRISCV() && !module.getModuleFlag("target-abi")) {
        module.addModuleFlag(llvm::Module::Error,
                             "target-abi",
                             llvm::MDString::get(module.getContext(), riscv_abi_name(machine)));
    }
}

auto emit_object_file(llvm::Module&                module,
                      llvm::TargetMachine&         target_machine,
                      const std::filesystem::path& output_path,
                      bool                         verify) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();

    module.setDataLayout(target_machine.createDataLayout());
    module.setTargetTriple(target_machine.getTargetTriple());
    widen_extended_arguments_in_two(module, target_machine);

    const auto           output_path_str{output_path.string()};
    std::error_code      ec;
    llvm::raw_fd_ostream dest{output_path_str, ec, llvm::sys::fs::OF_None};

    if (ec) {
        return make_codegen_err(
            fmt::format("Could not open file '{}' for writing: {}", output_path_str, ec.message()),
            error::OBJECT_EMISSION_FAILED);
    }

    llvm::legacy::PassManager pass_manager;
    if (target_machine.addPassesToEmitFile(
            pass_manager, dest, nullptr, llvm::CodeGenFileType::ObjectFile, !verify)) {
        return make_codegen_err(fmt::format("Target machine '{}' cannot emit an object file",
                                            target_machine.getTargetTriple().str()),
                                error::OBJECT_EMISSION_FAILED);
    }

    const emission_diagnostics diagnostics{module.getContext()};
    {
        PROFILE_SCOPE("LLVM Machine Code Emission");
        pass_manager.run(module);
        dest.flush();
    }
    if (const auto message{diagnostics.first_error()}) {
        return make_codegen_err(*message, error::OBJECT_EMISSION_FAILED);
    }
    return {};
}

auto emit_lto_bitcode_file(llvm::Module&                module,
                           const llvm::TargetMachine&   target_machine,
                           const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    module.setDataLayout(target_machine.createDataLayout());
    module.setTargetTriple(target_machine.getTargetTriple());

    // The linker compiles with a target machine of its own, which takes the CPU from each function
    const auto cpu{target_machine.getTargetCPU()};
    const auto features{target_machine.getTargetFeatureString()};
    for (auto& fn : module) {
        if (fn.isDeclaration()) { continue; }
        if (!fn.hasFnAttribute("target-cpu")) { fn.addFnAttr("target-cpu", cpu); }
        if (!features.empty() && !fn.hasFnAttribute("target-features")) {
            fn.addFnAttr("target-features", features);
        }
        // Ghoti links no C library, so the linker's optimizer may not introduce calls into one
        fn.addFnAttr("no-builtins");
    }

    const auto           output_path_str{output_path.string()};
    std::error_code      ec;
    llvm::raw_fd_ostream dest{output_path_str, ec, llvm::sys::fs::OF_None};
    if (ec) {
        return make_codegen_err(
            fmt::format("Could not open file '{}' for writing: {}", output_path_str, ec.message()),
            error::OBJECT_EMISSION_FAILED);
    }
    llvm::WriteBitcodeToFile(module, dest);
    dest.flush();
    return {};
}

auto emit_asm_string(llvm::Module& module, llvm::TargetMachine& target_machine, bool verify)
    -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();

    module.setDataLayout(target_machine.createDataLayout());
    module.setTargetTriple(target_machine.getTargetTriple());
    widen_extended_arguments_in_two(module, target_machine);

    std::string buffer;
    {
        llvm::raw_string_ostream string_os{buffer};
        llvm::buffer_ostream     dest{string_os};

        llvm::legacy::PassManager pass_manager;
        if (target_machine.addPassesToEmitFile(
                pass_manager, dest, nullptr, llvm::CodeGenFileType::AssemblyFile, !verify)) {
            return make_codegen_err(fmt::format("Target machine '{}' cannot emit assembly",
                                                target_machine.getTargetTriple().str()),
                                    error::ASM_EMISSION_FAILED);
        }

        const emission_diagnostics diagnostics{module.getContext()};
        PROFILE_SCOPE("LLVM Assembly Emission");
        pass_manager.run(module);
        if (const auto message{diagnostics.first_error()}) {
            return make_codegen_err(*message, error::ASM_EMISSION_FAILED);
        }
    }
    return buffer;
}

} // namespace ghoti::codegen
