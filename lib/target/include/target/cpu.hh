#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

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

} // namespace ghoti::target
