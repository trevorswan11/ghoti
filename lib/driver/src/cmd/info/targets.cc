#include "driver/cmd/info/targets.hh"

#include <algorithm>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/ostream.h>
#include <fmt/ranges.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "compiler/target/cpu.hh"
#include "compiler/target/triple.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::cmd {

namespace {

auto print_entries(std::ostream& out, const std::vector<target::cpu_entry>& entries) -> void {
    usize width{0};
    for (const auto& entry : entries) { width = std::max(width, entry.name.size()); }
    for (const auto& entry : entries) {
        if (entry.description.empty()) {
            fmt::println(out, "  {}", entry.name);
        } else {
            fmt::println(out, "  {:<{}}  {}", entry.name, width, entry.description);
        }
    }
}

[[nodiscard]] auto described(const std::vector<target::cpu_entry>& entries) -> lsp::json {
    auto list = lsp::json::array();
    for (const auto& entry : entries) {
        list.push_back(lsp::json{{"name", entry.name}, {"description", entry.description}});
    }
    return list;
}

template <typename Names> [[nodiscard]] auto named(const Names& names) -> lsp::json {
    auto list = lsp::json::array();
    for (const auto& name : names) { list.push_back(std::string{name}); }
    return list;
}

// The common triples whose backend this compiler has
[[nodiscard]] auto buildable_triples() -> std::vector<std::string_view> {
    std::vector<std::string_view> triples;
    for (const auto triple : target::common_triples()) {
        if (!codegen::unsupported_target(triple)) { triples.emplace_back(triple); }
    }
    return triples;
}

} // namespace

auto targets_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
    const auto host{target::host_triple()};
    const auto triple_str{opts_.target ? stdx::option<std::string_view>{*opts_.target}
                                       : stdx::none};
    if (opts_.target) {
        if (const auto problem{codegen::unsupported_target(*opts_.target)}) {
            return clap::fatal(error_stream_, *problem, clap::error::INVALID_TARGET);
        }
    }

    if (opts_.cpus || opts_.features) {
        const auto shown{opts_.target.value_or(host)};
        const auto fail{[&](const auto& diag) {
            return clap::fatal(error_stream_,
                               diag.get_message().value_or("the target is not usable"),
                               clap::error::INVALID_TARGET);
        }};
        lsp::json  out{{"target", shown}};
        if (opts_.cpus) {
            auto models{codegen::cpu_models_of(triple_str)};
            if (!models) { return fail(models.error()); }
            // The two every target takes come first, ahead of the models LLVM names
            std::erase_if(*models, [](const auto& m) { return m.name == "generic"; });
            models->insert(models->begin(), {{"generic", ""}, {"native", ""}});
            if (opts_.json) {
                out.set("cpus", named(*models | std::views::transform(&target::cpu_entry::name)));
            } else {
                fmt::println(out_stream_, "CPUs for {} (--cpu):", shown);
                print_entries(out_stream_, *models);
            }
        }
        if (opts_.features) {
            auto features{codegen::cpu_features_of(triple_str)};
            if (!features) { return fail(features.error()); }
            if (opts_.json) {
                out.set("features", described(*features));
            } else {
                if (opts_.cpus) { fmt::println(out_stream_, ""); }
                fmt::println(out_stream_, "CPU features for {} (--features +name,-name):", shown);
                print_entries(out_stream_, *features);
            }
        }
        if (opts_.json) { fmt::println(out_stream_, "{}", out.dump()); }
        return {};
    }

    std::vector<target::cpu_entry> archs;
    for (auto& arch : codegen::available_archs()) {
        archs.emplace_back(std::move(arch.name), std::move(arch.description));
    }
    const auto triples{buildable_triples()};

    if (opts_.json) {
        lsp::json out{{"host", host}};
        out.set("architectures", described(archs));
        out.set("operating_systems", named(target::target_os_names()));
        out.set("abis", named(target::target_abi_names()));
        out.set("common_targets", named(triples));
        fmt::println(out_stream_, "{}", out.dump());
        return {};
    }

    fmt::println(out_stream_, "Host target: {}", host);
    fmt::println(out_stream_, "");
    fmt::println(out_stream_,
                 "A target is written <arch>-<vendor>-<os>[-<abi>] and passed as --target.");
    fmt::println(out_stream_, "The vendor is any word, most often 'unknown'.");
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "Architectures:");
    print_entries(out_stream_, archs);
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "Operating systems:");
    fmt::println(out_stream_, "  {}", fmt::join(target::target_os_names(), ", "));
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "ABIs:");
    fmt::println(out_stream_, "  {}", fmt::join(target::target_abi_names(), ", "));
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "Common targets:");
    for (const auto triple : triples) { fmt::println(out_stream_, "  {}", triple); }
    fmt::println(out_stream_, "");
    fmt::println(out_stream_,
                 "Run 'ghoti targets --cpus --features [--target <triple>]' for a target's CPUs.");
    return {};
}

} // namespace ghoti::cmd
