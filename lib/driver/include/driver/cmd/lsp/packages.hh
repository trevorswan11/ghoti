#pragma once

#include <filesystem>
#include <string>

#include <gsl/span>

#include "driver/cmd/lsp/analysis_config.hh"

namespace ghoti::lsp {

// A configuration with a workspace's package in it, and what was wrong with its manifests
struct packaged_config {
    analysis_config config;
    std::string     problems{};
};

// `config` with the package whose `ghoti.gh` is at or above `root`, as a build of it sees it
[[nodiscard]] auto with_packages(analysis_config              config,
                                 const std::filesystem::path& root,
                                 gsl::span<const std::string> features,
                                 bool                         default_features) -> packaged_config;

} // namespace ghoti::lsp
