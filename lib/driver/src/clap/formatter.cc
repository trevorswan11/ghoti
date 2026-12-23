#include "driver/clap/formatter.hh"

#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <fmt/color.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <fmt/ranges.h>
#include <stdx/profiler.hh>
#include <stdx/string.hh>

#include "support/style.hh"

namespace ghoti::clap {

auto formatter::make_subcommands(const CLI::App* app, CLI::AppFormatMode) const -> std::string {
    PROFILE_FUNCTION();
    const auto subcmds{app->get_subcommands({})};
    if (subcmds.empty()) { return ""; }

    std::ostringstream ss;
    fmt::println(ss, "\n{}:\n", get_label("Commands"));
    for (const auto* sub : subcmds) {
        if (sub->get_disabled_by_default()) { continue; }
        ss << make_subcommand(sub);
    }
    return ss.str();
}

[[nodiscard]] auto formatter::make_group(std::string                     group,
                                         bool                            is_positional,
                                         std::vector<const CLI::Option*> opts) const
    -> std::string {
    PROFILE_FUNCTION();
    std::ostringstream ss;

    // The group name is altered to clean up help output
    if (group == "OPTIONS") {
        fmt::print(ss, "\nGeneral Options:\n\n");
    } else {
        fmt::print(ss, "\n{}:\n", group);
    }

    for (const auto* opt : opts) { fmt::print(ss, "{}", make_option(opt, is_positional)); }
    return ss.str();
}

auto formatter::make_usage(const CLI::App* app, std::string name) const -> std::string {
    PROFILE_FUNCTION();
    if (!app->get_usage().empty() || !app->get_parent()) {
        return CLI::Formatter::make_usage(app, std::move(name));
    }

    std::vector<std::string> path;
    for (const auto* at{app}; at->get_parent(); at = at->get_parent()) {
        path.emplace(path.begin(), at->get_name());
    }
    auto usage{CLI::Formatter::make_usage(
        app, fmt::format("{}: ghoti {}", get_label("Usage"), fmt::join(path, " ")))};

    // CLI11 opens with a newline and shouts its options badge, where the root's usage doesn't
    if (usage.starts_with('\n')) { usage.erase(0, 1); }
    if (const auto badge{usage.find(" [OPTIONS]")}; badge != std::string::npos) {
        usage.replace(badge, std::string_view{" [OPTIONS]"}.size(), " [options]");
    }
    return usage;
}

auto formatter::make_help(const CLI::App* app, std::string name, CLI::AppFormatMode mode) const
    -> std::string {
    PROFILE_FUNCTION();
    std::ostringstream ss;

    // Trim the second newline (final character) to prevent weird formatting
    const auto usage{make_usage(app, name)};
    ss << fmt::format(style::LIGHT_GREEN_BOLD, "info");
    fmt::print(ss, ": {}", stdx::string::substr(usage, 0, usage.size() - 1));

    fmt::print(ss, "{}", make_subcommands(app, mode));
    fmt::print(ss, "{}", make_groups(app, mode));

    return ss.str();
}

} // namespace ghoti::clap
