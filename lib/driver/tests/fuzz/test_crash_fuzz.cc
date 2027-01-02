#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <random>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "helpers/fuzz.hh"
#include "helpers/fuzz_lsp.hh"
#include "helpers/fuzz_reduce.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "syntax/builtins.hh"
#include "syntax/keywords.hh"

namespace ghoti::tests {

namespace {

constexpr usize MUTATIONS_PER_PROGRAM{3};
// The groups a campaign reduces before reporting, and how long each gets
constexpr usize                REDUCED_GROUPS{8};
constexpr std::chrono::seconds REDUCE_BUDGET{90};

[[nodiscard]] auto run_with(stdx::option<u32> exit_code,
                            std::string       output,
                            fuzz::oracle      check = fuzz::oracle::BUILD) -> fuzz::outcome {
    return {.name = "case", .exit_code = exit_code, .output = std::move(output), .check = check};
}

[[nodiscard]] auto repo_root() -> std::filesystem::path {
    const auto root{get_env("GHOTI_REPO_ROOT")};
    return root ? std::filesystem::path{*root} : std::filesystem::current_path();
}

[[nodiscard]] auto fuzz_dir() -> std::filesystem::path {
    const auto dir{get_env("GHOTI_FUZZ_DIR")};
    return dir ? std::filesystem::path{*dir}
               : std::filesystem::temp_directory_path() / "ghoti-fuzz";
}

[[nodiscard]] auto minutes_from_env() -> std::chrono::minutes {
    const auto budget{get_env("GHOTI_FUZZ_MINUTES")};
    return std::chrono::minutes{budget ? UNWRAP(string_utils::parse_int<u64>(*budget)) : 0};
}

auto print_summary(const fuzz::harness&        h,
                   const fuzz::failure_groups& groups,
                   std::string_view            summary) -> void {
    const auto known_file{fuzz_dir() / "known.txt"};
    const auto text{fuzz::report(h, groups, fuzz::read_known(known_file))};
    fuzz::add_known(known_file, groups);
    fmt::print("{}", text);
    fmt::println("{}", summary);
    CHECK(groups.empty());
}

// Shrinks the first reproducer of each group not seen in an earlier campaign
auto reduce_new_groups(const fuzz::harness& h, const fuzz::failure_groups& groups) -> void {
    const auto known{fuzz::read_known(fuzz_dir() / "known.txt")};
    usize      reduced{0};
    for (const auto& [sig, items] : groups) {
        if (reduced == REDUCED_GROUPS) { break; }
        const auto& first{items.front()};
        if (known.contains(sig) || first.check == fuzz::oracle::LSP) { continue; }
        const fuzz::fuzz_case c{first.name, path_utils::read_file(h.case_path(first.name))};
        if (const auto small{
                fuzz::reduce(h, c, std::chrono::steady_clock::now() + REDUCE_BUDGET)}) {
            std::ofstream out{h.case_path(small->name), std::ios::binary};
            out << small->source;
            ++reduced;
        }
    }
}

} // namespace

TEST_CASE("Fuzz tokens concatenate back to their source") {
    const std::string_view source{
        "const s = \"a\\\"b\"; let x\t= @as(u8, 12);\n\"open\ncaf\xC3\xA9"};
    const auto  tokens{fuzz::tokenize(source)};
    std::string joined;
    for (const auto token : tokens) { joined += token; }
    CHECK(joined == source);

    CHECK(std::ranges::contains(tokens, std::string_view{"\"a\\\"b\""}));
    CHECK(std::ranges::contains(tokens, std::string_view{"@as"}));
    CHECK(std::ranges::contains(tokens, std::string_view{"12"}));
    CHECK(std::ranges::contains(tokens, std::string_view{" "}));
    // An unterminated quote is its own token, and a multibyte character stays whole
    CHECK(std::ranges::contains(tokens, std::string_view{"\""}));
    CHECK(tokens.back() == "\xC3\xA9");
}

TEST_CASE("Fuzz raw string extraction") {
    const std::string_view cc{R"cc(f(R"(one)"); g(R"gh(two ")" still)gh"); R"bad)cc"};
    const auto             bodies{fuzz::raw_strings(cc)};
    REQUIRE(bodies.size() == 2);
    CHECK(bodies[0] == "one");
    CHECK(bodies[1] == R"x(two ")" still)x");
}

TEST_CASE("Fuzz string literals are joined and unescaped, and page samples cut out") {
    const std::string_view cc{"check(\"const a = 1;\\n\"\n      \"const b = \\\"x\\\";\", '\"', "
                              "R\"(raw \")\", \"c\"); // \"not one\"\n"};
    CHECK(fuzz::string_literals(cc) ==
          std::vector<std::string>{"const a = 1;\nconst b = \"x\";", "c"});
    CHECK(fuzz::code_samples("<code>{ `let a = 1;` }</code> and { `b` }") ==
          std::vector<std::string_view>{"let a = 1;", "b"});
}

TEST_CASE("Fuzz string literals keep the bytes their escapes stand for") {
    CHECK(fuzz::string_literals(R"x(f("'\xF0\x9F\x98\x80'", "\101\t\u00E9\"");)x") ==
          std::vector<std::string>{"'\xF0\x9F\x98\x80'", "A\t\xC3\xA9\""});
    CHECK(fuzz::string_literals(R"x(f("\x000041", "\1012");)x") ==
          std::vector<std::string>{"A", "A2"});
}

TEST_CASE("Fuzz seeds use every keyword, builtin and attribute") {
    ankerl::unordered_dense::set<std::string> words, builtins, attributes;
    for (const auto& program : fuzz::seed_programs(repo_root())) {
        std::string_view last;
        for (const auto token : fuzz::tokenize(program.source)) {
            words.emplace(token);
            // A name alone, as a local's may be, uses no builtin
            if (last == "@") { builtins.emplace(fmt::format("@{}", token)); }
            if (token.starts_with('@')) { builtins.emplace(token); }
            last = token;
        }
        // An attribute's name is one only in a `@[...]`
        for (usize at{program.source.find("@[")}; at != std::string::npos;
             at = program.source.find("@[", at + 2)) {
            const auto end{program.source.find(']', at)};
            const auto list{stdx::string::substr(program.source, at + 2, end - (at + 2))};
            for (const auto token : fuzz::tokenize(list)) { attributes.emplace(token); }
        }
    }
    std::vector<std::string_view> unused;
    for (const auto& [spelling, _] : syntax::ALL_KEYWORDS) {
        // One of several signs is several tokens
        const bool named{std::ranges::all_of(spelling, string_utils::is_word)};
        if (named && !words.contains(std::string{spelling})) { unused.emplace_back(spelling); }
    }
    for (const auto& def : syntax::ALL_BUILTINS) {
        if (!builtins.contains(std::string{def.name})) { unused.emplace_back(def.name); }
    }
    constexpr std::array known{
#define GHOTI_ATTRIBUTE(id, spelling, ...) std::string_view{spelling},
#include "ghoti/attribute_names.inc"
#undef GHOTI_ATTRIBUTE
    };
    for (const auto name : known) {
        if (!attributes.contains(std::string{name})) { unused.emplace_back(name); }
    }
    INFO("a program in lib/driver/tests/fuzz/features should use: "
         << fmt::format("{}", fmt::join(unused, ", ")));
    CHECK(unused.empty());
}

TEST_CASE("The feature programs the fuzzer starts from are accepted") {
    const tempdir dir{"fuzz_features"};
    usize         count{0};
    for (const auto& file : std::filesystem::directory_iterator{repo_root() / "lib" / "driver" /
                                                                "tests" / "fuzz" / "features"}) {
        const auto path{file.path().string()};
        const auto log{dir.path / "log.txt"};
        INFO(path);
        const auto exit_code{
            spawn_child_logged(mock_argv{ghoti_binary_path().string(), "analyze", path}, log)};
        INFO(path_utils::read_file(log));
        CHECK(exit_code == 0U);
        ++count;
    }
    CHECK(count > 0);
}

TEST_CASE("Fuzz mutations are reproducible from their seed") {
    const std::vector<fuzz::fuzz_case> programs{
        {"a", "pub const main = fn(): i32 { return 0; };"},
        {"b", "const S = struct { x: i32, y: bool, };"},
    };
    const auto first{fuzz::mutated_cases(programs, 7, MUTATIONS_PER_PROGRAM)};
    const auto again{fuzz::mutated_cases(programs, 7, MUTATIONS_PER_PROGRAM)};
    REQUIRE(first.size() == programs.size() * MUTATIONS_PER_PROGRAM);
    for (usize i{0}; i < first.size(); ++i) {
        CHECK(first[i].name == again[i].name);
        CHECK(first[i].source == again[i].source);
    }
    CHECK(first.front().name == "s7_a_0");
}

TEST_CASE("Fuzz crash classification") {
    CHECK_FALSE(fuzz::is_compiler_bug(run_with(0U, "")));
    CHECK_FALSE(fuzz::is_compiler_bug(run_with(14U, "x.gh:1:2: error: unknown name")));
    CHECK_FALSE(fuzz::is_compiler_bug(run_with(14U, "error: @panic: message in source")));
    // A diagnostic quoting a declaration named `panic`
    CHECK_FALSE(fuzz::is_compiler_bug(run_with(14U, "error: bad\n 8 | let panic: u8 = 1;")));
    CHECK(fuzz::is_compiler_bug(run_with(14U, "error: x\npanic: index out of bounds")));

    // A compile error exit with no reported error
    CHECK(fuzz::is_compiler_bug(run_with(14U, "warning: unused")));
    CHECK(fuzz::is_compiler_bug(run_with(3U, "")));
    CHECK(fuzz::is_compiler_bug(run_with(stdx::none, "")));
    CHECK(fuzz::is_compiler_bug(run_with(0U, "LLVM ERROR: out of registers")));
    CHECK(fuzz::is_compiler_bug(run_with(14U, "error: x\nthread 1 panic: oops")));
    CHECK(fuzz::is_compiler_bug(run_with(14U, "error\nf(int): C:\\src\\emit.cc:12:5: bad")));
    CHECK(fuzz::is_compiler_bug(run_with(14U, "error\nOperand must have the same type (i32)")));
    CHECK_FALSE(fuzz::is_compiler_bug(run_with(14U, "error\nf(int): C:\\src\\emit.cc:x:5")));

    SECTION("Verifier failures are bugs even as compile errors") {
        CHECK(fuzz::is_compiler_bug(run_with(14U, "error: module verification failed: bad")));
        CHECK(fuzz::is_compiler_bug(run_with(134U, "GIR verifier:\n  %3 uses %9")));
    }

    SECTION("Each check has its own clean exits") {
        CHECK_FALSE(
            fuzz::is_compiler_bug(run_with(19U, "error: bad syntax", fuzz::oracle::FORMAT)));
        CHECK(fuzz::is_compiler_bug(run_with(14U, "", fuzz::oracle::FORMAT)));
        CHECK(fuzz::is_compiler_bug(
            run_with(19U, "error: Something went wrong internally", fuzz::oracle::FORMAT)));
        CHECK(fuzz::is_compiler_bug(run_with(
            19U,
            "warning: file 'x.gh' was not formatted, since formatting it would change its meaning",
            fuzz::oracle::FORMAT)));
        // An analysis fails as a build does: with an error, or it is the compiler's bug
        CHECK_FALSE(
            fuzz::is_compiler_bug(run_with(14U, "error: bad syntax", fuzz::oracle::ANALYZE)));
        CHECK(fuzz::is_compiler_bug(run_with(14U, "", fuzz::oracle::ANALYZE)));
        CHECK(fuzz::is_compiler_bug(run_with(3U, "error: bad syntax", fuzz::oracle::ANALYZE)));
        CHECK_FALSE(fuzz::is_compiler_bug(run_with(0U, "", fuzz::oracle::LSP)));
        CHECK(fuzz::is_compiler_bug(run_with(18U, "", fuzz::oracle::LSP)));
    }

    SECTION("A flagged run is a bug whatever its exit") {
        auto run{run_with(0U, "formatting again changes line 3", fuzz::oracle::FORMAT)};
        run.flagged = true;
        CHECK(fuzz::is_compiler_bug(run));
        CHECK(fuzz::signature(run) == "fmt: formatting again changes line N");
    }

    SECTION("A changed meaning's signature names the syntax tree nodes it changed") {
        const auto run{
            run_with(19U,
                     "warning: file 'c1.gh' was not formatted, since formatting it would "
                     "change its meaning: the syntax trees first differ at line 39 of "
                     "their dumps:\n"
                     "    before: │   └─ ExplicitType (modifier: VALUE)\n"
                     "    after:  │   └─ IdentifierExpression: auto\n"
                     "error: the formatter would have changed a file's meaning",
                     fuzz::oracle::FORMAT)};
        CHECK(fuzz::signature(run) ==
              "fmt: would change its meaning: the syntax trees first differ at line N of their "
              "dumps: (ExplicitType (modifier: VALUE) -> IdentifierExpression: auto)");
    }
}

TEST_CASE("Fuzz signatures blank numbers at the earliest crash marker") {
    CHECK(fuzz::signature(run_with(14U, "error\nStack dump:\n0. at 0x1234\nLLVM ERROR: 12 bad")) ==
          "Stack dump:");
    CHECK(fuzz::signature(run_with(3U, "Assertion failed: i < 12, line 345\nmore")) ==
          "Assertion failed: i < N, line N");
    CHECK(fuzz::signature(run_with(3U, "first\nlast line\n\n")) == "exit=3 last line");
    CHECK(fuzz::signature(run_with(3U, "error\nno body (x): .\\lib/sema\\body.cc:16:7\nat x\n")) ==
          "no body (x): .\\lib/sema\\body.cc:N:N");
    CHECK(fuzz::signature(run_with(spawn_child_timeout_exit_code, "")) == "exit=TIMEOUT ");
    CHECK(fuzz::signature(run_with(3U, "Assertion failed: x", fuzz::oracle::LSP)) ==
          "lsp: Assertion failed: x");
}

TEST_CASE("Fuzz reduction shrinks while the failure holds") {
    const std::string source{
        "const a = 1;\nconst b = 2;\nconst S = struct { x: i32 };\n"
        "pub const main = fn(): i32 { let y = BUG + 3; return y; };\nconst c = 4;\n"};
    usize checked{0};

    const fuzz::first_failing_fn still_fails{
        [&](const std::vector<std::string>& candidates) -> stdx::option<usize> {
            checked += candidates.size();
            for (usize i{0}; i < candidates.size(); ++i) {
                if (candidates[i].contains("BUG")) { return i; }
            }
            return stdx::none;
        }};
    const auto reduced{fuzz::reduce_source(
        source, still_fails, std::chrono::steady_clock::now() + std::chrono::minutes{1})};
    CHECK(reduced.contains("BUG"));
    CHECK(reduced.size() <= 4);
    CHECK(checked > 0);
}

// `zig build fuzz-crash`: seeds, then mutants of the corpus that coverage grows, fed to ghoti-fuzz
// until `GHOTI_FUZZ_MINUTES` runs out. Crashes stay in `GHOTI_FUZZ_DIR`/crashes, and the corpus in
// `GHOTI_FUZZ_DIR`/corpus carries over to the next campaign. `GHOTI_FUZZ_SEED` fixes the mutations
TEST_CASE("Crash fuzz", "[.fuzz-crash]") {
    const auto budget{get_env("GHOTI_FUZZ_MINUTES")};
    if (!budget) { SKIP("set GHOTI_FUZZ_MINUTES"); }

    auto programs{fuzz::seed_programs(repo_root())};
    REQUIRE_FALSE(programs.empty());
    const auto corpus_dir{fuzz_dir() / "corpus"};
    std::ranges::move(fuzz::read_cases(corpus_dir), std::back_inserter(programs));

    const auto h{fuzz::harness::from_env()};
    REQUIRE(std::filesystem::exists(h.ghoti));

    const auto   replay_seed{get_env("GHOTI_FUZZ_SEED")};
    const u64    seed{replay_seed ? UNWRAP(string_utils::parse_int<u64>(*replay_seed))
                                  : u64{std::random_device{}()}};
    const auto   start{std::chrono::steady_clock::now()};
    fuzz::corpus evolving{corpus_dir};
    const auto result{fuzz::run_campaign(h, programs, evolving, seed, start + minutes_from_env())};
    reduce_new_groups(h, result.groups);

    const std::chrono::duration<f64, std::ratio<60>> elapsed{std::chrono::steady_clock::now() -
                                                             start};
    for (const auto& [time, name] : result.slowest) {
        fmt::println("slow: {} ms {}", time.count(), name);
    }
    print_summary(h,
                  result.groups,
                  fmt::format("crash fuzz: seed {}, {} bad groups, {} cases, corpus {}, {} edges, "
                              "{:.1f} min",
                              seed,
                              result.groups.size(),
                              result.cases,
                              result.corpus_size,
                              result.edges,
                              elapsed.count()));
}

// `zig build fuzz-crash -Dfuzz-replay=<dir>`: every .gh file in `GHOTI_FUZZ_REPLAY` run once
//
// Use to recheck saved crashes. Pointing it at the crashes dir drops the cases that no longer crash
TEST_CASE("Crash fuzz replay", "[.fuzz-replay]") {
    const auto replay_dir{get_env("GHOTI_FUZZ_REPLAY")};
    if (!replay_dir) { SKIP("set GHOTI_FUZZ_REPLAY"); }
    const auto h{fuzz::harness::from_env()};
    REQUIRE(std::filesystem::exists(h.ghoti));

    const std::filesystem::path dir{*replay_dir};
    const auto                  cases{fuzz::read_cases(dir)};
    fuzz::failure_groups        groups;
    fuzz::group_into(groups, fuzz::failures_of(h.run_all(cases)));

    // Saved language server sessions run again too
    usize sessions{0};
    for (const auto& entry : std::filesystem::directory_iterator{dir}) {
        if (entry.path().extension() != ".lsp") { continue; }
        const auto run{
            fuzz::run_lsp(h, entry.path().stem().string(), path_utils::read_file(entry.path()))};
        if (fuzz::is_compiler_bug(run)) { fuzz::group_into(groups, {run}); }
        ++sessions;
    }
    print_summary(
        h,
        groups,
        fmt::format(
            "{} bad groups of {} cases and {} sessions", groups.size(), cases.size(), sessions));
}

// `zig build fuzz-reduce -Dfuzz-case=<file>`: shrinks one crashing case for `GHOTI_FUZZ_MINUTES`,
// writing `<name>.min.gh` next to it, or `<name>.min.lsp` for a language server session
TEST_CASE("Crash fuzz reduce", "[.fuzz-reduce]") {
    const auto file{get_env("GHOTI_FUZZ_CASE")};
    if (!file) { SKIP("set GHOTI_FUZZ_CASE"); }
    const std::filesystem::path path{*file};
    const auto                  h{fuzz::harness::from_env()};
    REQUIRE(std::filesystem::exists(h.ghoti));

    if (path.extension() == ".lsp") {
        const auto script{path_utils::read_file(path)};
        const auto budget{std::max(minutes_from_env(), std::chrono::minutes{1})};
        const auto small{fuzz::reduce_session(
            h, path.stem().string(), script, std::chrono::steady_clock::now() + budget)};
        REQUIRE(small);
        const auto out_path{path.parent_path() / fmt::format("{}.min.lsp", path.stem().string())};
        std::ofstream{out_path, std::ios::binary} << *small;
        fmt::println("{} -> {} bytes: {}", script.size(), small->size(), out_path.string());
        return;
    }

    const fuzz::fuzz_case c{path.stem().string(), path_utils::read_file(path)};
    const auto            budget{std::max(minutes_from_env(), std::chrono::minutes{1})};
    const auto            small{fuzz::reduce(h, c, std::chrono::steady_clock::now() + budget)};
    REQUIRE(small);
    const auto out_path{path.parent_path() / fmt::format("{}.gh", small->name)};
    std::ofstream{out_path, std::ios::binary} << small->source;
    fmt::println("{} -> {} bytes: {}", c.source.size(), small->source.size(), out_path.string());
}

} // namespace ghoti::tests
