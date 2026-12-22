#pragma once

#include <array>
#include <string_view>

#include <gsl/span>
#include <stdx/types.hh>

namespace ghoti::target {

// LLVM's `MAX_SUBTARGET_WORDS`: a family has at most 384 features
inline constexpr usize CPU_FEATURE_WORDS{6};

// Features by their position in a family's table, sorted by name as LLVM sorts them
using feature_bits = std::array<u64, CPU_FEATURE_WORDS>;

struct cpu_feature_row {
    std::string_view name;
    std::string_view description;
    feature_bits     implies;
};

struct cpu_model_row {
    std::string_view name;
    feature_bits     implies;
    feature_bits     tune_implies;
};

struct cpu_family_rows {
    std::string_view                 name;
    gsl::span<const cpu_feature_row> features;
    gsl::span<const cpu_model_row>   models;
};

} // namespace ghoti::target
