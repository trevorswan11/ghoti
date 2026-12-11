#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <ranges>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/fingerprint.hh"
#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

using clock = std::chrono::steady_clock;

// What a session opens: a workspace folder and one file in it
struct workload {
    std::string           name;
    std::filesystem::path root;
    std::filesystem::path file;
    // Where hover and references ask, as an LSP `Position`
    lsp::json target;
};

// One number per measurement, in milliseconds, in the order they were taken
using measurements = std::vector<std::pair<std::string, f64>>;

constexpr usize            RUNS{5};
constexpr std::string_view PEAK_MEMORY{"peak memory, MiB"};

[[nodiscard]] auto elapsed_ms(clock::time_point since) -> f64 {
    return std::chrono::duration<f64, std::milli>(clock::now() - since).count();
}

[[nodiscard]] auto median(std::vector<f64> samples) -> f64 {
    std::ranges::sort(samples);
    return samples[samples.size() / 2];
}

// The median time of `RUNS` calls to `run`
template <typename Run> [[nodiscard]] auto timed(Run&& run, usize runs = RUNS) -> f64 {
    std::vector<f64> samples;
    for (usize i{0}; i < runs; ++i) {
        const auto start{clock::now()};
        run(i);
        samples.emplace_back(elapsed_ms(start));
    }
    return median(std::move(samples));
}

// `text` with a comment at the end of line `line`
[[nodiscard]] auto with_line_comment(std::string_view text, usize line, usize n) -> std::string {
    usize at{0};
    for (usize i{0}; i < line; ++i) { at = text.find('\n', at) + 1; }
    const auto end{text.find('\n', at)};
    return fmt::format("{} // edit {}{}", text.substr(0, end), n, text.substr(end));
}

// Where the first function body its importers don't read starts, past its `{`
[[nodiscard]] auto first_body(const std::string& text) -> usize {
    mod::parse_cache cache;
    const auto       parsed{cache.get("bench.gh", text)};
    const auto       bodies{mod::elided_bodies(parsed->source, parsed->ast)};
    REQUIRE_FALSE(bodies.empty());
    return bodies.front().start + 1;
}

// The position of the first declared name in `text`
[[nodiscard]] auto first_declaration(std::string_view text) -> lsp::json {
    constexpr std::string_view DECL{"pub const "};
    const auto                 at{text.find(DECL)};
    REQUIRE(at != std::string_view::npos);
    usize line{0};
    usize line_start{0};
    for (usize i{0}; i < at; ++i) {
        if (text[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    return {{"line", line}, {"character", at + DECL.size() - line_start}};
}

// A formatted file of `count` chained functions, each using the one field of `S` once
[[nodiscard]] auto chained_functions(usize count) -> std::string {
    std::string text{"const S = struct { v: i32 };\n"
                     "\n"
                     "pub const step0 = fn(x: i32): i32 {\n"
                     "    return x;\n"
                     "};\n"};
    for (usize i{1}; i < count; ++i) {
        text += fmt::format("\n"
                            "pub const step{} = fn(x: i32): i32 {{\n"
                            "    let s = S{{\n"
                            "        .v = x,\n"
                            "    }};\n"
                            "    let y = s.v;\n"
                            "    return step{}(y + 1);\n"
                            "}};\n",
                            i,
                            i - 1);
    }
    return text;
}

// `text` with every line's leading whitespace removed
[[nodiscard]] auto unindented(std::string_view text) -> std::string {
    std::string out;
    bool        line_start{true};
    for (const char c : text) {
        if (line_start && (c == ' ' || c == '\t')) { continue; }
        line_start = c == '\n';
        out += c;
    }
    return out;
}

// `scratch` holds documents the measurements open only in the editor
[[nodiscard]] auto measure(const workload&              work,
                           const std::filesystem::path& binary,
                           const std::filesystem::path& scratch) -> measurements {
    measurements out;
    // Printed as taken, so a long run shows where it is
    const auto record{[&](std::string_view metric, f64 ms) {
        fmt::println(std::cout,
                     "{} {}: {:.1f}{}",
                     work.name,
                     metric,
                     ms,
                     metric == PEAK_MEMORY ? "" : " ms");
        std::cout.flush();
        out.emplace_back(metric, ms);
    }};
    const auto uri{path_utils::path_to_uri(work.file)};
    const auto text{path_utils::read_file(work.file)};
    const auto at{
        [&] { return lsp::json{{"textDocument", {{"uri", uri}}}, {"position", work.target}}; }};

    // The server's default debounce, as an editor runs it
    const auto  started{clock::now()};
    lsp_session session{{.debounce_ms = "150", .workspace = work.root, .binary = binary}};
    session.open(uri, text);
    record("cold start to diagnostics", elapsed_ms(started));

    // A broken file would time the parser's recovery instead of the work
    INFO(fmt::format("{} diagnostics: {}", work.name, session.diagnostics(uri).dump()));
    REQUIRE(session.diagnostics(uri).empty());

    {
        auto params = at();
        params.set("context", {{"includeDeclaration", true}});
        DISCARD(session.request("textDocument/references", std::move(params)));
    }

    // Each edit adds a comment, so nothing semantic changes and the target stays put
    usize      edits{0};
    const auto edited{[&] { return fmt::format("{}// edit {}\n", text, ++edits); }};
    const auto target_line{read<usize>(work.target["line"])};
    const auto edited_at_target{[&] { return with_line_comment(text, target_line, ++edits); }};

    // Timed until hover is answered, then reads edit diagnostics so the next starts clean
    const auto hover_after{[&](const auto& edit) {
        std::vector<f64> samples;
        for (usize i{0}; i < RUNS; ++i) {
            session.send_change(uri, edit());
            const auto start{clock::now()};
            DISCARD(session.request("textDocument/hover", at()));
            samples.emplace_back(elapsed_ms(start));
            session.await_diagnostics(uri);
        }
        return median(std::move(samples));
    }};
    // On the edited line the hover waits for an analysis of the new text
    record("edit to hover at the edit", hover_after(edited_at_target));
    // Elsewhere the analysis from before the edit answers it
    record("hover away from an edit", hover_after(edited));
    record("edit to diagnostics", timed([&](usize) { session.change(uri, edited()); }));

    // References wait for the analysis of every file in the workspace, not only the open ones
    record("edit to whole workspace", timed([&](usize) {
               session.send_change(uri, edited());
               auto params = at();
               params.set("context", {{"includeDeclaration", true}});
               DISCARD(session.request("textDocument/references", std::move(params)));
               session.await_diagnostics(uri);
           }));

    // A statement half typed in a function body, as most keystrokes leave the text
    const auto body{first_body(text)};
    const auto unfinished{[&] {
        auto typed{text};
        typed.insert(body, fmt::format("\n    let edit{} = ", ++edits));
        return typed;
    }};
    record("unfinished statement to diagnostics",
           timed([&](usize) { session.change(uri, unfinished()); }));

    // A name two letters in, where completion also searches every module for what it could be
    const auto body_line{static_cast<usize>(std::ranges::count(text.substr(0, body), '\n')) + 1};
    record("edit to completion", timed([&](usize) {
               const auto line{fmt::format("    let edit{} = st", ++edits)};
               auto       typed{text};
               typed.insert(body, fmt::format("\n{}", line));
               session.send_change(uri, typed);
               const auto response = session.request(
                   "textDocument/completion",
                   {{"textDocument", {{"uri", uri}}},
                    {"position", {{"line", body_line}, {"character", line.size()}}}});
               // An empty answer is fast too, and would pass for a working one
               REQUIRE_FALSE(response.member("result").member("items").empty());
               session.await_diagnostics(uri);
           }));
    session.change(uri, edited());

    record("hover", timed([&](usize) { DISCARD(session.request("textDocument/hover", at())); }));
    record("references", timed([&](usize) {
               auto params = at();
               params.set("context", {{"includeDeclaration", true}});
               DISCARD(session.request("textDocument/references", std::move(params)));
           }));
    record("documentSymbol", timed([&](usize) {
               DISCARD(session.request("textDocument/documentSymbol",
                                       {{"textDocument", {{"uri", uri}}}}));
           }));
    record("workspace/symbol",
           timed([&](usize) { DISCARD(session.request("workspace/symbol", {{"query", ""}})); }));
    // Each answer is checked, since a refusal (`null`) is fast too and would pass for either
    const auto format_time{[&](std::string_view document, bool changes) {
        return timed([&](usize) {
            const auto response =
                session.request("textDocument/formatting",
                                {{"textDocument", {{"uri", document}}},
                                 {"options", {{"tabSize", 4}, {"insertSpaces", true}}}});
            const auto edits{response.member("result")};
            INFO(fmt::format("{} formatting {}", work.name, document));
            REQUIRE(edits.is_array());
            CHECK(edits.empty() != changes);
        });
    }};
    // A formatted file comes back unchanged, which skips checking the result and sends no text.
    // The edits above appended comments, which the formatter would move
    session.change(uri, text);
    record("formatting, unchanged", format_time(uri, false));

    // The same text with no indentation, which the formatter must change
    const auto unformatted{
        path_utils::path_to_uri(scratch / fmt::format("{}-unformatted.gh", work.name))};
    session.open(unformatted, unindented(text));
    record("formatting, changed", format_time(unformatted, true));

    // What the session grew to over all of the above, which a `0` row says couldn't be read
    constexpr f64 MIB{1024.0 * 1024.0};
    record(PEAK_MEMORY, static_cast<f64>(session.peak_memory_bytes().value_or(0)) / MIB);
    return out;
}

// A target from the plan's section 8: `workload`'s `metric` must not exceed it after a phase
struct budget {
    std::string_view workload;
    std::string_view metric;
    f64              after_phase1;
    f64              after_phase2;
};

constexpr std::array BUDGETS{
    budget{"repo", "edit to hover at the edit", 400, 50},
    budget{"repo", "edit to completion", 400, 50},
    budget{"repo", "hover away from an edit", 5, 5},
    budget{"repo", "edit to diagnostics", 700, 200},
    budget{"repo", "cold start to diagnostics", 1'000, 300},
    budget{"big80k", "references", 50, 50},
    budget{"big16k", "formatting, changed", 150, 150},
    budget{"repo", PEAK_MEMORY, 600, 400},
};

// How far a number may drift above its baseline before it counts as a regression
[[nodiscard]] auto regressed(f64 now, f64 before) -> bool {
    constexpr f64 SLACK_RATIO{1.25};
    constexpr f64 SLACK_MS{5};
    return now > before * SLACK_RATIO + SLACK_MS;
}

auto print_table(const std::vector<std::pair<std::string, measurements>>& results) -> void {
    std::string header{fmt::format("{:<28}", "ms, but for the last row")};
    for (const auto& [name, _] : results) { header += fmt::format("{:>12}", name); }
    fmt::println(std::cout, "{}", header);
    for (usize row{0}; row < results.front().second.size(); ++row) {
        std::string line{fmt::format("{:<28}", results.front().second[row].first)};
        for (const auto& [_, numbers] : results) {
            line += fmt::format("{:>12.1f}", numbers[row].second);
        }
        fmt::println(std::cout, "{}", line);
    }
}

} // namespace

TEST_CASE("language server latency stays within its baseline", "[.bench-lsp]") {
    // Runs the server itself for peak memory, unless `GHOTI_BENCH_SUPERVISED=1`
    if (get_env("GHOTI_BENCH_SUPERVISED").value_or("") != "1") {
        set_env("GHOTI_LSP_NO_SUPERVISOR", "1");
    }
    const auto binary{get_env_path("GHOTI_BENCH_GHOTI").value_or(ghoti_binary_path())};
    const auto repo{get_env_path("GHOTI_REPO_ROOT").value_or(std::filesystem::current_path())};
    const auto out_dir{get_env_path("GHOTI_BENCH_DIR").value_or(repo / "zig-out" / "bench-lsp")};
    const auto record{get_env("GHOTI_BENCH_RECORD").value_or("") == "1"};
    const auto budget_phase{std::string{get_env("GHOTI_BENCH_BUDGET").value_or("none")}};

    tempdir         generated{"bench_lsp"};
    const auto      write_big{[&](std::string_view name, usize functions) {
        // Binary, since `tempdir::write` would turn its newlines into CRLF
        std::ofstream out{generated.path / fmt::format("{}.gh", name), std::ios::binary};
        out << chained_functions(functions);
        return generated.path / fmt::format("{}.gh", name);
    }};
    constexpr usize SMALL_FUNCTIONS{2'000};
    constexpr usize LARGE_FUNCTIONS{10'000};
    // `v` in `const S = struct { v: i32 };`, used once by every function
    const lsp::json field{{"line", 0}, {"character", 19}};

    const auto                  std_file{repo / "lib" / "std" / "mem" / "allocator.gh"};
    const auto                  repo_file{repo / "lib" / "std" / "fmt" / "fmt.gh"};
    const auto                  app_file{repo / "examples" / "allocator.gh"};
    const std::vector<workload> workloads{
        {.name   = "std",
         .root   = repo / "lib" / "std",
         .file   = std_file,
         .target = first_declaration(path_utils::read_file(std_file))},
        {.name   = "repo",
         .root   = repo,
         .file   = repo_file,
         .target = first_declaration(path_utils::read_file(repo_file))},
        // A program outside std that reads it, as most workspaces are
        {.name   = "app",
         .root   = repo / "examples",
         .file   = app_file,
         .target = first_declaration(path_utils::read_file(app_file))},
        {.name   = "big16k",
         .root   = generated.path,
         .file   = write_big("big16k", SMALL_FUNCTIONS),
         .target = field},
        {.name   = "big80k",
         .root   = generated.path,
         .file   = write_big("big80k", LARGE_FUNCTIONS),
         .target = field},
    };

    // `GHOTI_BENCH_WORKLOADS=repo,big16k` measures only those, as a bisect does
    const auto only{std::string{get_env("GHOTI_BENCH_WORKLOADS").value_or("")}};
    std::vector<std::pair<std::string, measurements>> results;
    for (const auto& work : workloads) {
        const bool wanted{only.empty() ||
                          std::ranges::contains(only | std::views::split(',') |
                                                    std::views::transform([](auto part) {
                                                        return std::string_view{part};
                                                    }),
                                                std::string_view{work.name})};
        if (wanted) { results.emplace_back(work.name, measure(work, binary, generated.path)); }
    }
    REQUIRE_FALSE(results.empty());
    print_table(results);

    auto current = lsp::json::object();
    for (const auto& [name, numbers] : results) {
        auto row = lsp::json::object();
        for (const auto& [metric, ms] : numbers) { row.set(metric, ms); }
        current.set(name, std::move(row));
    }
    std::filesystem::create_directories(out_dir);
    generated.write(out_dir / "results.json", current.dump());

    // The first run, or a recording one, becomes the baseline later runs are held to
    const auto baseline_path{out_dir / "baseline.json"};
    if (record || !path_utils::is_file(baseline_path)) {
        generated.write(baseline_path, current.dump());
        fmt::println(std::cout, "recorded the baseline in {}", path_utils::display(baseline_path));
    } else {
        const auto baseline = lsp::json::parse(path_utils::read_file(baseline_path));
        REQUIRE(baseline);
        for (const auto& [name, numbers] : results) {
            for (const auto& [metric, ms] : numbers) {
                const auto before{baseline->member(name).member(metric)};
                if (!before.is_number()) { continue; }
                INFO(fmt::format(
                    "{} {}: {:.1f}, baseline {:.1f}", name, metric, ms, read<f64>(before)));
                CHECK_FALSE(regressed(ms, read<f64>(before)));
            }
        }
    }

    if (budget_phase == "none") { return; }
    for (const auto& limit : BUDGETS) {
        const auto ceiling{budget_phase == "phase2" ? limit.after_phase2 : limit.after_phase1};
        for (const auto& [name, numbers] : results) {
            if (name != limit.workload) { continue; }
            for (const auto& [metric, ms] : numbers) {
                if (metric != limit.metric) { continue; }
                const auto unit{metric == PEAK_MEMORY ? "" : " ms"};
                INFO(fmt::format("{} {}: {:.1f}{}, budget {:.0f}{} after {}",
                                 name,
                                 metric,
                                 ms,
                                 unit,
                                 ceiling,
                                 unit,
                                 budget_phase));
                CHECK(ms <= ceiling);
            }
        }
    }
}

} // namespace ghoti::tests
