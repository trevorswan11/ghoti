#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/TargetParser/Triple.h>

#include "codegen/target.hh"
#include "target/cpu.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view REGENERATE{
    "the tables are behind this LLVM; run `zig build gen-cpu-features`"};

// Each family as the generator reads it
constexpr std::array<std::pair<std::string_view, std::string_view>, 10> PROBES{{
    {"x86", "x86_64-unknown-unknown"},
    {"aarch64", "aarch64-unknown-unknown"},
    {"arm", "arm-unknown-unknown"},
    {"riscv", "riscv64-unknown-unknown"},
    {"wasm", "wasm32-unknown-unknown"},
    {"powerpc", "powerpc64-unknown-unknown"},
    {"mips", "mips64-unknown-unknown"},
    {"s390x", "s390x-unknown-unknown"},
    {"loongarch", "loongarch64-unknown-unknown"},
    {"sparc", "sparc64-unknown-unknown"},
}};

[[nodiscard]] auto subtarget(const llvm::Triple& triple, std::string_view cpu, std::string_view fs)
    -> std::unique_ptr<llvm::MCSubtargetInfo> {
    std::string error;
    const auto* found{llvm::TargetRegistry::lookupTarget(triple, error)};
    if (found == nullptr) { return nullptr; }
    return std::unique_ptr<llvm::MCSubtargetInfo>{found->createMCSubtargetInfo(triple, cpu, fs)};
}

// What LLVM itself enables for `options`, named as the family names them
[[nodiscard]] auto llvm_enabled(const target::target_options& options) -> std::vector<std::string> {
    const auto               triple{target::resolve_target_triple(options.triple_str)};
    const auto               family{target::cpu_feature_family_of(triple)};
    const auto               baseline{target::machine_baseline_for(triple, options)};
    const auto               info{subtarget(triple, baseline.cpu, baseline.features)};
    std::vector<std::string> enabled;
    if (!info || !family) { return enabled; }
    const auto& bits{info->getFeatureBits()};
    for (const auto& kv : info->getAllProcessorFeatures()) {
        if (!bits.test(kv.Value)) { continue; }
        const auto at{std::ranges::find(family->llvm_names, std::string_view{kv.key()})};
        if (at != family->llvm_names.end()) {
            enabled.emplace_back(
                family->ghoti_names[static_cast<usize>(at - family->llvm_names.begin())]);
        }
    }
    return enabled;
}

auto check_same(const target::target_options& options) -> void {
    const auto ours{target::resolve_target_cpu(options)};
    REQUIRE(ours);
    INFO(fmt::format("{} --cpu {} --features '{}'",
                     options.triple_str.value_or("host"),
                     options.cpu,
                     options.features));
    INFO(REGENERATE);
    CHECK(ours->enabled == llvm_enabled(options));
}

} // namespace

TEST_CASE("The CPU feature tables match the linked LLVM's") {
    codegen::initialize_all_targets();
    for (const auto& [name, probe] : PROBES) {
        const llvm::Triple triple{std::string{probe}};
        const auto         info{subtarget(triple, "", "")};
        const auto         family{target::cpu_feature_family_of(triple)};
        INFO(name);
        // A family is in the tables exactly when its backend is linked
        REQUIRE(static_cast<bool>(info) == family.has_value());
        if (!info) { continue; }

        std::vector<std::string> names;
        std::vector<std::string> descriptions;
        for (const auto& kv : info->getAllProcessorFeatures()) {
            names.emplace_back(kv.key());
            descriptions.emplace_back(kv.desc());
        }
        INFO(REGENERATE);
        CHECK(family->llvm_names == names);
        CHECK(family->descriptions == descriptions);

        std::vector<std::string> models;
        for (const auto& kv : info->getAllProcessorDescriptions()) {
            models.emplace_back(kv.key());
        }
        const auto ours{target::cpu_models_of(triple)};
        CHECK(std::ranges::equal(ours, models, {}, &target::cpu_entry::name));
    }
}

TEST_CASE("Every CPU model resolves to the features LLVM gives it") {
    codegen::initialize_all_targets();
    for (const auto& [name, probe] : PROBES) {
        const llvm::Triple triple{std::string{probe}};
        if (!target::cpu_feature_family_of(triple)) { continue; }
        for (const auto& model : target::cpu_models_of(triple)) {
            check_same({.triple_str = std::string{probe}, .cpu = model.name});
        }
    }
}

TEST_CASE("Common triples, their baselines and --features resolve as LLVM does") {
    codegen::initialize_all_targets();
    for (const auto triple_str : target::common_triples()) {
        const auto triple{target::resolve_target_triple(triple_str)};
        const auto family{target::cpu_feature_family_of(triple)};
        if (!family) { continue; }
        check_same({.triple_str = std::string{triple_str}});

        // Turning a feature on or off brings what it implies, or takes what implies it
        for (usize i{0}; i < family->llvm_names.size(); i += 7) {
            for (const char sign : {'+', '-'}) {
                check_same({.triple_str = std::string{triple_str},
                            .features   = fmt::format("{}{}", sign, family->llvm_names[i])});
            }
        }
    }
}

} // namespace ghoti::tests
