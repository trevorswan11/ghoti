#include "target/cpu.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <llvm/ADT/StringRef.h>
#include <llvm/TargetParser/AArch64TargetParser.h>
#include <llvm/TargetParser/ARMTargetParser.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/fixed/vector.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "cpu_rows.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::target {

namespace {

#include "cpu_tables.inc"

static_assert(std::size(CPU_FAMILY_ROWS) <= MAX_CPU_FEATURE_FAMILIES);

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

[[nodiscard]] auto rows_of(const llvm::Triple& triple) -> stdx::option<const cpu_family_rows&> {
    const auto name{family_name_of(triple)};
    if (!name) { return stdx::none; }
    for (const auto& rows : CPU_FAMILY_ROWS) {
        if (rows.name == *name) { return rows; }
    }
    return stdx::none;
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

[[nodiscard]] auto built_families() -> const std::vector<cpu_feature_family>& {
    static const auto families{[] {
        std::vector<cpu_feature_family> out;
        for (const auto& rows : CPU_FAMILY_ROWS) {
            cpu_feature_family family{
                .name = rows.name, .llvm_names = {}, .ghoti_names = {}, .descriptions = {}};
            for (const auto& row : rows.features) {
                family.llvm_names.emplace_back(row.name);
                family.descriptions.emplace_back(row.description);
            }
            family.ghoti_names = ghoti_feature_names(family.llvm_names);
            out.emplace_back(std::move(family));
        }
        return out;
    }()};
    return families;
}

[[nodiscard]] auto test(const feature_bits& bits, usize at) noexcept -> bool {
    return ((bits[at / 64] >> (at % 64)) & 1U) != 0;
}

auto set(feature_bits& bits, usize at) noexcept -> void { bits[at / 64] |= u64{1} << (at % 64); }
auto reset(feature_bits& bits, usize at) noexcept -> void {
    bits[at / 64] &= ~(u64{1} << (at % 64));
}

[[nodiscard]] auto any(const feature_bits& bits) noexcept -> bool {
    return std::ranges::any_of(bits, [](u64 word) { return word != 0; });
}

// LLVM's `SetImpliedBits`: everything `implies` reaches, transitively
auto set_implied(feature_bits& bits, feature_bits implies, const cpu_family_rows& rows) -> void {
    auto reached{implies};
    while (any(implies)) {
        feature_bits next{};
        for (usize i{0}; i < rows.features.size(); ++i) {
            if (!test(implies, i)) { continue; }
            for (usize w{0}; w < next.size(); ++w) { next[w] |= rows.features[i].implies[w]; }
        }
        for (usize w{0}; w < next.size(); ++w) {
            implies[w] = next[w] & ~reached[w];
            reached[w] |= implies[w];
        }
    }
    for (usize w{0}; w < bits.size(); ++w) { bits[w] |= reached[w]; }
}

// LLVM's `ClearImpliedBits`: every feature that implies the one at `at`, transitively
auto clear_implied(feature_bits& bits, usize at, const cpu_family_rows& rows) -> void {
    for (usize i{0}; i < rows.features.size(); ++i) {
        if (!test(rows.features[i].implies, at)) { continue; }
        reset(bits, i);
        clear_implied(bits, i, rows);
    }
}

[[nodiscard]] auto feature_at(std::string_view name, const cpu_family_rows& rows)
    -> stdx::option<usize> {
    const auto it{std::ranges::lower_bound(rows.features, name, {}, &cpu_feature_row::name)};
    if (it == rows.features.end() || it->name != name) { return stdx::none; }
    return static_cast<usize>(it - rows.features.begin());
}

[[nodiscard]] auto model_named(std::string_view name, const cpu_family_rows& rows)
    -> stdx::option<const cpu_model_row&> {
    const auto it{std::ranges::lower_bound(rows.models, name, {}, &cpu_model_row::name)};
    if (it == rows.models.end() || it->name != name) { return stdx::none; }
    return *it;
}

// The CPU and features LLVM's backend for `triple` resolves `cpu` and `features` as
struct subtarget_request {
    std::string cpu;
    std::string features;
};

// Each backend's own `create*MCSubtargetInfo` defaults, before its tables are read
[[nodiscard]] auto backend_request(const llvm::Triple& triple,
                                   std::string_view    cpu,
                                   std::string_view    features) -> subtarget_request {
    subtarget_request req{std::string{cpu}, std::string{features}};
    const auto        prefixed{[&](std::string prefix) {
        if (prefix.empty()) { return; }
        req.features = req.features.empty() ? prefix : fmt::format("{},{}", prefix, req.features);
    }};
    switch (triple.getArch()) {
    case llvm::Triple::x86:
    case llvm::Triple::x86_64: {
        std::string mode{triple.isX86_64() ? "+64bit-mode,-32bit-mode,-16bit-mode,+sse2"
                         : triple.getEnvironment() != llvm::Triple::CODE16
                             ? "-64bit-mode,+32bit-mode,-16bit-mode"
                             : "-64bit-mode,-32bit-mode,+16bit-mode"};
        if (triple.isX32()) { mode += ",+x32"; }
        prefixed(std::move(mode));
        if (req.cpu.empty()) { req.cpu = "generic"; }
        break;
    }
    case llvm::Triple::aarch64:
    case llvm::Triple::aarch64_be:
        req.cpu = llvm::AArch64::resolveCPUAlias(req.cpu).str();
        if (req.cpu.empty()) {
            req.cpu = triple.isArm64e() ? "apple-a12" : "generic";
            if (req.features.empty()) { req.features = "+v8a"; }
        }
        break;
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb: {
        std::string arch;
        const auto  kind{llvm::ARM::parseArch(triple.getArchName())};
        if (kind != llvm::ARM::ArchKind::INVALID && (req.cpu.empty() || req.cpu == "generic")) {
            arch = fmt::format("+{}", llvm::ARM::getArchName(kind).str());
        }
        if (triple.isThumb()) { arch += arch.empty() ? "+thumb-mode,+v4t" : ",+thumb-mode,+v4t"; }
        if (triple.isOSWindows()) { arch += arch.empty() ? "+noarm" : ",+noarm"; }
        prefixed(std::move(arch));
        break;
    }
    case llvm::Triple::riscv32:
    case llvm::Triple::riscv64:
        if (req.cpu.empty() || req.cpu == "generic") {
            req.cpu = triple.isArch64Bit() ? "generic-rv64" : "generic-rv32";
        }
        break;
    case llvm::Triple::ppc:
    case llvm::Triple::ppcle:
    case llvm::Triple::ppc64:
    case llvm::Triple::ppc64le:
        if (triple.isOSAIX()) { prefixed("+aix"); }
        break;
    case llvm::Triple::mips:
    case llvm::Triple::mipsel:
    case llvm::Triple::mips64:
    case llvm::Triple::mips64el:
        if (req.cpu.empty() || req.cpu == "generic") {
            const bool r6{triple.getSubArch() == llvm::Triple::MipsSubArch_r6};
            req.cpu =
                triple.isMIPS32() ? (r6 ? "mips32r6" : "mips32") : (r6 ? "mips64r6" : "mips64");
        }
        break;
    case llvm::Triple::loongarch32:
    case llvm::Triple::loongarch64:
        if (req.cpu.empty() || req.cpu == "generic") {
            req.cpu = triple.isArch64Bit() ? "generic-la64" : "generic-la32";
        }
        break;
    case llvm::Triple::sparc:
    case llvm::Triple::sparcel:
    case llvm::Triple::sparcv9:
        if (req.cpu.empty()) { req.cpu = triple.getArch() == llvm::Triple::sparcv9 ? "v9" : "v8"; }
        break;
    case llvm::Triple::wasm32:
    case llvm::Triple::wasm64:
        if (req.cpu.empty()) { req.cpu = "generic"; }
        break;
    default: break;
    }
    return req;
}

// LLVM's `RISCV::updateCZceFeatureImplications`: compressed extensions that follow from others
auto riscv_compressed_implications(feature_bits& bits, const cpu_family_rows& rows) -> void {
    const auto has{[&](std::string_view name) {
        const auto at{feature_at(name, rows)};
        return at && test(bits, *at);
    }};
    const auto add{[&](std::string_view name) {
        if (const auto at{feature_at(name, rows)}) { set(bits, *at); }
    }};
    const bool rv64{has("64bit")};
    const bool y{has("experimental-y")};
    if (has("c") && has("d") && !has("zcd") && !(rv64 && y)) { add("zcd"); }
    if (!has("zcf") && !rv64 && !y && has("f") && (has("c") || has("zce"))) { add("zcf"); }
    if (!has("c") && has("zca")) {
        const bool c{rv64 ? y || !has("d") || has("zcd")
                          : (!has("d") || has("zcd")) && (y || !has("f") || has("zcf"))};
        if (c) { add("c"); }
    }
    if (!has("zce") && has("zca") && has("zcb") && has("zcmp") && has("zcmt") &&
        (rv64 || y || !has("f") || has("zcf"))) {
        add("zce");
    }
}

// LLVM's `getFeatures`: the CPU's features and tuning, then each `+name` or `-name` in order
[[nodiscard]] auto resolve_bits(const llvm::Triple&    triple,
                                const cpu_family_rows& rows,
                                std::string_view       cpu,
                                std::string_view       features) -> feature_bits {
    const auto   req{backend_request(triple, cpu, features)};
    feature_bits bits{};
    if (const auto model{model_named(req.cpu, rows)}) {
        set_implied(bits, model->implies, rows);
        set_implied(bits, model->tune_implies, rows);
    }
    for (const auto flag : llvm::split(llvm::StringRef{req.features}, ',')) {
        if (flag.empty() || (flag.front() != '+' && flag.front() != '-')) { continue; }
        const auto at{feature_at(flag.drop_front(), rows)};
        if (!at) { continue; }
        if (flag.front() == '+') {
            set(bits, *at);
            set_implied(bits, rows.features[*at].implies, rows);
        } else {
            reset(bits, *at);
            clear_implied(bits, *at, rows);
        }
    }

    if (triple.isRISCV()) { riscv_compressed_implications(bits, rows); }

    // A 64-bit SPARC always has its 64-bit feature
    if (triple.isSPARC64()) {
        if (const auto at{feature_at("64bit", rows)}) { set(bits, *at); }
    }
    return bits;
}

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

} // namespace

auto cpu_feature_families()
    -> stdx::fixed::vector<gsl::not_null<const cpu_feature_family*>, MAX_CPU_FEATURE_FAMILIES> {
    stdx::fixed::vector<gsl::not_null<const cpu_feature_family*>, MAX_CPU_FEATURE_FAMILIES> out;
    for (const auto& family : built_families()) { out.emplace_back(&family); }
    return out;
}

auto cpu_feature_family_of(const llvm::Triple& triple) -> stdx::option<const cpu_feature_family&> {
    const auto name{family_name_of(triple)};
    if (!name) { return stdx::none; }
    for (const auto& family : built_families()) {
        if (family.name == *name) { return family; }
    }
    return stdx::none;
}

// What `generic` means per target: what its OS ABI assumes, which `--features` then adjusts
auto machine_baseline_for(const llvm::Triple& triple, const target_options& options)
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

auto check_cpu_request(const llvm::Triple& triple, const target_options& options)
    -> stdx::result<void, std::string> {
    if (options.cpu == "native") {
        const llvm::Triple host{llvm::sys::getProcessTriple()};
        if (host.getArch() != triple.getArch()) {
            return stdx::err{fmt::format("'--cpu native' describes this machine ({}), which can't "
                                         "run code for '{}'; name a CPU instead",
                                         host.getArchName().str(),
                                         triple.str())};
        }
    }

    // LLVM only warns about an unknown CPU or feature and carries on without it; ghoti rejects them
    const auto rows{rows_of(triple)};
    if (!rows) { return {}; }
    if (options.cpu != "generic" && options.cpu != "native" && !model_named(options.cpu, *rows)) {
        return stdx::err{
            fmt::format("Unknown CPU '{}' for '{}'", options.cpu, triple.getArchName().str())};
    }
    for (auto feature : llvm::split(llvm::StringRef{options.features}, ',')) {
        feature = feature.trim();
        if (feature.empty()) { continue; }
        if (feature.front() == '+' || feature.front() == '-') { feature = feature.drop_front(); }
        if (!feature_at(feature, *rows)) {
            return stdx::err{fmt::format(
                "Unknown CPU feature '{}' for '{}'", feature.str(), triple.getArchName().str())};
        }
    }
    return {};
}

auto resolve_target_cpu(const target_options& options) -> stdx::result<target_cpu, std::string> {
    const auto triple{resolve_target_triple(options.triple_str)};
    TRY(check_cpu_request(triple, options));

    const auto baseline{machine_baseline_for(triple, options)};
    target_cpu cpu{.model = baseline.cpu, .enabled = {}, .family = stdx::none};
    const auto rows{rows_of(triple)};
    const auto family{cpu_feature_family_of(triple)};
    if (!rows || !family) { return cpu; }
    cpu.family.emplace(family->name);

    const auto bits{resolve_bits(triple, *rows, baseline.cpu, baseline.features)};
    for (usize i{0}; i < rows->features.size(); ++i) {
        if (test(bits, i)) { cpu.enabled.emplace_back(family->ghoti_names[i]); }
    }
    return cpu;
}

auto cpu_models_of(const llvm::Triple& triple) -> std::vector<cpu_entry> {
    std::vector<cpu_entry> models;
    if (const auto rows{rows_of(triple)}) {
        for (const auto& row : rows->models) { models.emplace_back(std::string{row.name}, ""); }
    }
    return models;
}

auto cpu_features_of(const llvm::Triple& triple) -> std::vector<cpu_entry> {
    std::vector<cpu_entry> features;
    if (const auto rows{rows_of(triple)}) {
        for (const auto& row : rows->features) {
            features.emplace_back(std::string{row.name}, std::string{row.description});
        }
    }
    return features;
}

} // namespace ghoti::target
