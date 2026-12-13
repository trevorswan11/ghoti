#include "driver/cmd/info/targets.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "driver/clap/error.hh"

namespace ghoti::cmd {

namespace {

using namespace std::string_view_literals;

// Triples people reach for, listed only when their backend is linked in
constexpr std::array COMMON_TRIPLES{
    "x86_64-unknown-linux-gnu"sv,
    "aarch64-unknown-linux-gnu"sv,
    "i686-unknown-linux-gnu"sv,
    "armv7-unknown-linux-gnueabihf"sv,
    "riscv64-unknown-linux-gnu"sv,
    "riscv32-unknown-linux-gnu"sv,
    "powerpc64le-unknown-linux-gnu"sv,
    "loongarch64-unknown-linux-gnu"sv,
    "x86_64-w64-windows-gnu"sv,
    "x86_64-pc-windows-msvc"sv,
    "i686-w64-windows-gnu"sv,
    "i686-pc-windows-msvc"sv,
    "x86_64-apple-macos"sv,
    "arm64-apple-macos"sv,
    "x86_64-unknown-freebsd"sv,
    "wasm32-unknown-unknown"sv,
    "riscv64-unknown-elf"sv,
    "riscv32-unknown-elf"sv,
};

auto print_entries(std::ostream& out, const std::vector<codegen::cpu_entry>& entries) -> void {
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

} // namespace

auto targets_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
    const auto host{codegen::host_triple()};
    const auto triple_str{opts_.target ? stdx::option<std::string_view>{*opts_.target}
                                       : stdx::none};
    if (opts_.target) {
        if (const auto problem{codegen::unsupported_target(*opts_.target)}) {
            return clap::fatal_error(error_stream_, *problem, clap::error::INVALID_TARGET);
        }
    }

    if (opts_.cpus || opts_.features) {
        const auto shown{opts_.target.value_or(host)};
        const auto fail{[&](const auto& diag) {
            return clap::fatal_error(error_stream_,
                                     diag.get_message().value_or("the target is not usable"),
                                     clap::error::INVALID_TARGET);
        }};
        if (opts_.cpus) {
            auto models{codegen::cpu_models_of(triple_str)};
            if (!models) { return fail(models.error()); }
            fmt::println(out_stream_, "CPUs for {} (--cpu):", shown);
            fmt::println(out_stream_, "  generic");
            fmt::println(out_stream_, "  native");
            std::erase_if(*models, [](const auto& m) { return m.name == "generic"; });
            print_entries(out_stream_, *models);
        }
        if (opts_.features) {
            auto features{codegen::cpu_features_of(triple_str)};
            if (!features) { return fail(features.error()); }
            if (opts_.cpus) { fmt::println(out_stream_, ""); }
            fmt::println(out_stream_, "CPU features for {} (--features +name,-name):", shown);
            print_entries(out_stream_, *features);
        }
        return {};
    }

    fmt::println(out_stream_, "Host target: {}", host);
    fmt::println(out_stream_, "");
    fmt::println(out_stream_,
                 "A target is written <arch>-<vendor>-<os>[-<abi>] and passed as --target.");
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "Architectures:");
    std::vector<codegen::cpu_entry> archs;
    for (auto& arch : codegen::available_archs()) {
        archs.emplace_back(std::move(arch.name), std::move(arch.description));
    }
    print_entries(out_stream_, archs);
    fmt::println(out_stream_, "");

    fmt::println(out_stream_, "Common targets:");
    for (const auto triple : COMMON_TRIPLES) {
        if (codegen::unsupported_target(triple)) { continue; }
        fmt::println(out_stream_, "  {}", triple);
    }
    fmt::println(out_stream_, "");
    fmt::println(out_stream_,
                 "Run 'ghoti targets --cpus --features [--target <triple>]' for a target's CPUs.");
    return {};
}

} // namespace ghoti::cmd
