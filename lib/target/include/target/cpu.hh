#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <stdx/fixed/vector.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "target/options.hh"

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::target {

// How many architecture families ghoti names CPU features for
constexpr usize MAX_CPU_FEATURE_FAMILIES{10};

// One architecture family's CPU features
struct cpu_feature_family {
    std::string_view         name; // The `builtin.<name>` namespace: `x86`, `aarch64`, `riscv`, ...
    std::vector<std::string> llvm_names;   // LLVM's spelling, in LLVM's (sorted) order
    std::vector<std::string> ghoti_names;  // Index-aligned with `llvm_names`
    std::vector<std::string> descriptions; // LLVM's summary of each, index-aligned too
};

// The CPU code is generated for and the features it may use
struct target_cpu {
    std::string               model;
    std::vector<std::string>  enabled; // ghoti names, in family order
    stdx::option<std::string> family;
};

// A CPU model or feature `--cpu` / `--features` accepts, with LLVM's summary where it has one
struct cpu_entry {
    std::string name;
    std::string description;
};

// Every family, built once from the generated tables
[[nodiscard]] auto cpu_feature_families()
    -> stdx::fixed::vector<gsl::not_null<const cpu_feature_family*>, MAX_CPU_FEATURE_FAMILIES>;

// The family `triple`'s architecture belongs to, if ghoti knows one
[[nodiscard]] auto cpu_feature_family_of(const llvm::Triple& triple)
    -> stdx::option<const cpu_feature_family&>;

// The CPU and feature string a target machine for `options` is made with, and the ABI it names
struct machine_baseline {
    std::string      cpu;
    std::string      features;
    std::string_view abi;
};

[[nodiscard]] auto machine_baseline_for(const llvm::Triple& triple, const target_options& options)
    -> machine_baseline;

// Why `options` names a CPU or feature `triple` doesn't have, or `native` for another machine
[[nodiscard]] auto check_cpu_request(const llvm::Triple& triple, const target_options& options)
    -> stdx::result<void, std::string>;

// The CPU `options` builds for and every feature it enables, as LLVM resolves them
[[nodiscard]] auto resolve_target_cpu(const target_options& options)
    -> stdx::result<target_cpu, std::string>;

// The CPU models and the features of `triple`'s architecture, each sorted by name
[[nodiscard]] auto cpu_models_of(const llvm::Triple& triple) -> std::vector<cpu_entry>;
[[nodiscard]] auto cpu_features_of(const llvm::Triple& triple) -> std::vector<cpu_entry>;

} // namespace ghoti::target
