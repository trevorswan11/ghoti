#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/fuzz.hh"
#include "helpers/fuzz_lsp.hh"
#include "helpers/fuzz_syntax.hh"
#include "support/env.hh"
#include "support/string_utils.hh"
#include "support/test.hh"

namespace ghoti::tests {

// `zig build fuzz-lsp`: sessions of random edits, requests and cancels against each seed program,
// fed to `ghoti-fuzz lsp` until `GHOTI_FUZZ_MINUTES` runs out. Failing sessions stay in
// `GHOTI_FUZZ_DIR`/crashes as .lsp files, which `-Dfuzz-replay` runs again
TEST_CASE("Language server fuzz", "[.fuzz-lsp]") {
    const auto budget{get_env("GHOTI_FUZZ_MINUTES")};
    if (!budget) { SKIP("set GHOTI_FUZZ_MINUTES"); }
    const auto root{get_env("GHOTI_REPO_ROOT")};
    const auto programs{
        fuzz::seed_programs(root ? std::filesystem::path{*root} : std::filesystem::current_path())};
    REQUIRE_FALSE(programs.empty());
    const auto h{fuzz::harness::from_env()};
    REQUIRE(std::filesystem::exists(h.ghoti));

    fuzz::fragment_pool pool;
    for (const auto& program : programs) {
        pool.add(program.source, fuzz::node_spans(program.source));
    }

    const auto      seed{u64{std::random_device{}()}};
    const auto      deadline{std::chrono::steady_clock::now() +
                             std::chrono::minutes{UNWRAP(string_utils::parse_int<u32>(*budget))}};
    std::mt19937_64 rng{seed};
    fuzz::failure_groups groups;
    usize                sessions{0};
    for (usize round{0}; std::chrono::steady_clock::now() < deadline; ++round) {
        // Scripts come from one generator in order, so a seed replays them
        std::vector<std::string> names;
        std::vector<std::string> scripts;
        for (usize i{0}; i < h.jobs * 4; ++i) {
            const auto& program{
                programs[std::uniform_int_distribution<usize>{0, programs.size() - 1}(rng)]};
            auto name{fmt::format("lsp_s{}_r{}_{}", seed, round, i)};
            scripts.emplace_back(
                fuzz::lsp_script(program.source, fuzz::session_uri(h, name), pool, rng));
            names.emplace_back(std::move(name));
        }

        std::vector<fuzz::outcome> runs(scripts.size());
        fuzz::for_each_parallel(scripts.size(), h.jobs, [&](usize i) {
            runs[i] = fuzz::run_lsp(h, names[i], scripts[i]);
        });
        std::vector<fuzz::outcome> failures;
        for (auto& run : runs) {
            if (fuzz::is_compiler_bug(run)) { failures.emplace_back(std::move(run)); }
        }
        fuzz::group_into(groups, std::move(failures));
        sessions += scripts.size();
    }

    fmt::print("{}", fuzz::report(h, groups));
    fmt::println("lsp fuzz: seed {}, {} bad groups, {} sessions", seed, groups.size(), sessions);
    CHECK(groups.empty());
}

} // namespace ghoti::tests
