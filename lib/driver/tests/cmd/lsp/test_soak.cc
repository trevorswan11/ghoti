#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <ratio>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/fingerprint.hh"
#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/json.hh"
#include "helpers/lsp_session.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using clock = std::chrono::steady_clock;

constexpr f64 MIB{1024.0 * 1024.0};

// Where the first function body in `text` starts, past its `{`
[[nodiscard]] auto first_body(const std::string& text) -> usize {
    mod::parse_cache cache;
    const auto       parsed{cache.get("soak.gh", text)};
    const auto       bodies{mod::elided_bodies(parsed->source, parsed->ast)};
    REQUIRE_FALSE(bodies.empty());
    return bodies.front().start + 1;
}

// The LSP position of byte `at` in `text`
[[nodiscard]] auto position_of(std::string_view text, usize at) -> lsp::json {
    const auto line{std::ranges::count(text.substr(0, at), '\n')};
    const auto start{text.rfind('\n', at == 0 ? 0 : at - 1)};
    return {{"line", line}, {"character", start == std::string_view::npos ? at : at - start - 1}};
}

[[nodiscard]] auto median(std::vector<f64> samples) -> f64 {
    std::ranges::sort(samples);
    return samples[samples.size() / 2];
}

} // namespace

// Edits, requests, opens and closes over the repo for `GHOTI_SOAK_MINUTES`
TEST_CASE("the language server's memory levels off over a long editing session", "[.lsp-soak]") {
    const auto minutes{get_env("GHOTI_SOAK_MINUTES")};
    if (!minutes) { SKIP("set GHOTI_SOAK_MINUTES"); }
    // The server itself, so the memory read is its own
    set_env("GHOTI_LSP_NO_SUPERVISOR", "1");
    const auto repo{get_env_path("GHOTI_REPO_ROOT").value_or(std::filesystem::current_path())};

    const auto                                 main_file{repo / "lib" / "std" / "fmt" / "fmt.gh"};
    const std::array<std::filesystem::path, 4> others{
        repo / "lib" / "std" / "mem" / "allocator.gh",
        repo / "lib" / "std" / "types" / "array_list.gh",
        repo / "lib" / "std" / "heap" / "arena_allocator.gh",
        repo / "examples" / "allocator.gh",
    };

    // `GHOTI_SOAK_LOG` keeps the server's own log, which says why it stopped if it does
    std::vector<std::string> arguments;
    if (const auto log{get_env("GHOTI_SOAK_LOG")}) {
        arguments = {"--log-file", std::string{*log}};
    }
    lsp_session session{
        {.debounce_ms = "150", .workspace = repo, .arguments = std::move(arguments)}};
    const auto main_uri{path_utils::path_to_uri(main_file)};
    const auto main_text{path_utils::read_file(main_file)};
    const auto main_body{first_body(main_text)};
    session.open(main_uri, main_text);

    const auto       budget{std::chrono::minutes{UNWRAP(string_utils::parse_int<u32>(*minutes))}};
    const auto       started{clock::now()};
    std::vector<f64> samples;
    for (usize cycle{0}; clock::now() - started < budget; ++cycle) {
        // A statement typed into a body, then finished, as most edits go
        auto typed{main_text};
        typed.insert(main_body, fmt::format("\n    let soak{} = ", cycle));
        session.change(main_uri, typed);
        typed.insert(main_body + fmt::format("\n    let soak{} = ", cycle).size(), "1;");
        session.change(main_uri, typed);

        const auto at = position_of(typed, main_body + 9);
        const auto where{
            [&] { return lsp::json{{"textDocument", {{"uri", main_uri}}}, {"position", at}}; }};
        DISCARD(session.request("textDocument/hover", where()));
        DISCARD(session.request("textDocument/completion", where()));
        {
            auto params = where();
            params.set("context", {{"includeDeclaration", true}});
            DISCARD(session.request("textDocument/references", std::move(params)));
        }
        DISCARD(session.request("workspace/symbol", {{"query", fmt::format("soak{}", cycle)}}));

        // Another file opened, edited and closed, which the server must let go of again
        const auto& other{others[cycle % others.size()]};
        const auto  other_uri{path_utils::path_to_uri(other)};
        const auto  other_text{path_utils::read_file(other)};
        session.open(other_uri, other_text);
        session.change(other_uri, fmt::format("{}// soak {}\n", other_text, cycle));
        DISCARD(session.request("textDocument/documentSymbol",
                                {{"textDocument", {{"uri", other_uri}}}}));
        session.notify("textDocument/didClose", {{"textDocument", {{"uri", other_uri}}}});

        const auto held{session.memory_bytes()};
        REQUIRE(held);
        samples.emplace_back(static_cast<f64>(*held) / MIB);
        if (cycle % 50 == 0) {
            fmt::println(std::cout,
                         "soak: {:.1f} min, cycle {}, {:.0f} MiB",
                         std::chrono::duration<f64, std::ratio<60>>(clock::now() - started).count(),
                         cycle,
                         samples.back());
            std::cout.flush();
        }
    }

    // Warm by the end of the first quarter, so the second quarter's high is the level to hold
    constexpr usize QUARTERS{4};
    REQUIRE(samples.size() >= QUARTERS * 2);
    const auto quarter{samples.size() / QUARTERS};
    const auto settled{
        *std::ranges::max_element(samples.begin() + static_cast<isize>(quarter),
                                  samples.begin() + static_cast<isize>(2 * quarter))};
    const auto last{median({samples.end() - static_cast<isize>(quarter), samples.end()})};

    constexpr f64 GROWTH{1.2};
    constexpr f64 SLACK_MIB{64};
    INFO(fmt::format("{} cycles: settled at {:.0f} MiB, last quarter's median {:.0f} MiB",
                     samples.size(),
                     settled,
                     last));
    CHECK(last <= settled * GROWTH + SLACK_MIB);
}

} // namespace ghoti::tests
