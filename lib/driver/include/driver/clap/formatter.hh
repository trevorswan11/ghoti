#pragma once

#include <string>
#include <vector>

#include <CLI/CLI.hpp>
#include <CLI/Formatter.hpp>

namespace ghoti::clap {

class formatter final : public CLI::Formatter {
  public:
    // A flag's value when given bare, as `--emit-gir`'s, is the driver's own and not shown
    formatter() noexcept { enable_default_flag_values(false); }

    [[nodiscard]] auto make_subcommands(const CLI::App* app, CLI::AppFormatMode) const
        -> std::string override;

    [[nodiscard]] auto
    make_group(std::string group, bool is_positional, std::vector<const CLI::Option*> opts) const
        -> std::string override;

    // A subcommand's usage names the command path, as `ghoti build-exe`, not the binary's path
    [[nodiscard]] auto make_usage(const CLI::App* app, std::string name) const
        -> std::string override;

    [[nodiscard]] auto make_help(const CLI::App*    app,
                                 std::string        name,
                                 CLI::AppFormatMode mode) const -> std::string override;
};

} // namespace ghoti::clap
