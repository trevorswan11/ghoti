#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "helpers/fuzz_syntax.hh"

namespace ghoti::tests::fuzz {

struct fuzz_case {
    std::string name;
    std::string source;
};

// A case named with this suffix builds in release_fast mode
constexpr std::string_view RELEASE_SUFFIX{"_rf"};

[[nodiscard]] constexpr auto is_release_case(std::string_view name) -> bool {
    return name.ends_with(RELEASE_SUFFIX);
}

// Bodies of raw string literals (`R"tag(...)tag"`) in C++ source, in order of appearance
[[nodiscard]] auto raw_strings(std::string_view cc_source) -> std::vector<std::string_view>;
// The ordinary string literals in C++ source, those beside one another joined and unescaped
[[nodiscard]] auto string_literals(std::string_view cc_source) -> std::vector<std::string>;
// The code between backticks on a page of the docs site
[[nodiscard]] auto code_samples(std::string_view page) -> std::vector<std::string_view>;

// Seed programs: the compiler and driver tests' raw strings, examples/*.gh and the .gh files of
// lib/ under `repo_root`
[[nodiscard]] auto seed_programs(const std::filesystem::path& repo_root) -> std::vector<fuzz_case>;

// The .gh files directly in `dir`, named by their stems
[[nodiscard]] auto read_cases(const std::filesystem::path& dir) -> std::vector<fuzz_case>;

// Splits source into whitespace runs, identifiers, numbers, strings and single characters
[[nodiscard]] auto tokenize(std::string_view source) -> std::vector<std::string_view>;

// One random token-level edit: truncate, delete, duplicate, swap, replace, rename, splice, or swap
// a type, literal or qualifier for another
[[nodiscard]] auto mutate(std::string_view source, std::mt19937_64& rng) -> std::string;

// `source` with each limit it raises on compile-time work kept to what a case has time for
[[nodiscard]] auto with_affordable_limits(std::string_view source) -> std::string;

// `per_program` mutations of every program, named after the seed, program and mutation index
[[nodiscard]] auto mutated_cases(const std::vector<fuzz_case>& programs,
                                 u64                           seed,
                                 usize per_program) -> std::vector<fuzz_case>;

// Which check of a case found the bug
enum class oracle : u8 {
    BUILD,
    FORMAT,
    LSP,
    // `ghoti analyze` over a program a build rejected, which reads past its syntax errors
    ANALYZE,
};

struct outcome {
    std::string       name;
    stdx::option<u32> exit_code;
    std::string       output;
    oracle            check{oracle::BUILD};
    // A bug the harness found itself, where the exit code and output look fine
    bool flagged{false};
};

// Where the output of a compiler crash begins, if it has one
[[nodiscard]] auto find_crash_marker(std::string_view output) -> stdx::option<usize>;

// True when the run is a compiler bug rather than a clean success or a diagnostic
[[nodiscard]] auto is_compiler_bug(const outcome& run) -> bool;

// Groups failures by their check and crash site, with numbers blanked out
[[nodiscard]] auto signature(const outcome& run) -> std::string;

// Hit counts of the edges one ghoti run reached, from a `ghoti-fuzz` coverage file
struct coverage {
    struct edge_hit {
        u32 edge;
        u8  hits;
    };

    u32                   edges{0};
    std::vector<edge_hit> hits;
};

[[nodiscard]] auto read_coverage(const std::filesystem::path& file) -> stdx::option<coverage>;

// Every (edge, hit count bucket) pair the runs so far reached, like AFL's virgin map
class coverage_map {
  public:
    // How many pairs `run` reached that no earlier run did, now added
    auto merge(const coverage& run) -> usize;
    // How many pairs `run` would add, without adding them
    [[nodiscard]] auto novelty(const coverage& run) const -> usize;
    [[nodiscard]] auto edges_reached() const noexcept -> usize { return edges_reached_; }

  private:
    std::vector<u8> seen_;
    usize           edges_reached_{0};
};

// Calls `fn` with every index below `count`, `jobs` threads at a time
auto for_each_parallel(usize count, usize jobs, const std::function<void(usize)>& fn) -> void;

// Every check of one case
struct case_run {
    // The bug if a check found one, otherwise the build's run
    outcome                   result;
    std::vector<coverage>     coverage;
    std::chrono::milliseconds elapsed{};

    [[nodiscard]] auto is_bug() const -> bool { return is_compiler_bug(result); }
};

struct harness {
    std::filesystem::path ghoti;
    // Cases are written and run here
    std::filesystem::path work_dir;
    // Failing cases and their logs move here for reproduction
    std::filesystem::path cases_dir;
    usize                 jobs{8};
    // Also format each case twice, checking the second pass changes nothing
    bool check_format{true};

    // Built from `GHOTI`, `GHOTI_FUZZ_DIR` and `GHOTI_FUZZ_JOBS`, defaulting to zig-out/bin/ghoti,
    // a temp dir and the hardware threads
    [[nodiscard]] static auto from_env() -> harness;

    [[nodiscard]] auto run_one(const fuzz_case& c) const -> case_run;
    // Every case's run, in order, `jobs` at a time
    [[nodiscard]] auto run_all(const std::vector<fuzz_case>& cases) const -> std::vector<case_run>;
    // `ghoti <args>` run with its output captured writing coverage to `coverage_file` under `env`
    [[nodiscard]] auto
    run_command(std::string_view                                        name,
                const std::vector<std::string>&                         args,
                stdx::option<std::filesystem::path>                     stdin_file    = stdx::none,
                stdx::option<std::filesystem::path>                     coverage_file = stdx::none,
                const std::vector<std::pair<std::string, std::string>>& env = {}) const -> outcome;
    [[nodiscard]] auto case_path(std::string_view name) const -> std::filesystem::path;
    // Moves a failing case's files from the work dir into the cases dir
    auto keep(std::string_view name) const -> void;
};

// The bugs among `runs`, sorted by name
[[nodiscard]] auto failures_of(const std::vector<case_run>& runs) -> std::vector<outcome>;

// Failure names by signature
using failure_groups = ankerl::unordered_dense::map<std::string, std::vector<outcome>>;

auto group_into(failure_groups& groups, std::vector<outcome> failures) -> void;

// The largest groups first, with up to four reproducer paths each. Groups whose signature is in
// `known` are marked as seen in an earlier campaign
[[nodiscard]] auto report(const harness&                                   h,
                          const failure_groups&                            groups,
                          const ankerl::unordered_dense::set<std::string>& known = {})
    -> std::string;

// Signatures from earlier campaigns, one per line of `file`
[[nodiscard]] auto read_known(const std::filesystem::path& file)
    -> ankerl::unordered_dense::set<std::string>;
auto add_known(const std::filesystem::path& file, const failure_groups& groups) -> void;

// A program the coverage-guided loop keeps mutating
struct corpus_entry {
    fuzz_case              program;
    std::vector<node_span> spans;
    usize                  picked{0};
    // How many new coverage pairs it brought, which makes it worth more picks
    usize novelty{0};
};

// The programs worth mutating, picked with a bias toward small, recent and productive ones
class corpus {
  public:
    explicit corpus(std::filesystem::path dir) : dir_{std::move(dir)} {}

    // Adds `program`, saving it under the corpus dir when `save` is set
    auto               add(fuzz_case program, usize novelty, bool save) -> void;
    [[nodiscard]] auto pick(std::mt19937_64& rng) -> corpus_entry&;
    [[nodiscard]] auto size() const noexcept -> usize { return entries_.size(); }
    [[nodiscard]] auto pool() const noexcept -> const fragment_pool& { return pool_; }

    // A mutant of a picked entry: a stack of one to eight token and syntax edits, sometimes
    // crossed with another entry first
    [[nodiscard]] auto mutant(std::mt19937_64& rng, std::string name) -> fuzz_case;

  private:
    std::filesystem::path     dir_;
    std::vector<corpus_entry> entries_;
    fragment_pool             pool_;
};

// Fuzzes `programs` until `deadline`: seeds first, then mutants of the corpus that coverage grows.
// Without coverage files (a plain ghoti build) every mutant comes straight from the seeds
struct campaign_result {
    failure_groups groups;
    usize          cases{0};
    usize          corpus_size{0};
    usize          edges{0};
    // The slowest non-failing cases, which may point at compile time blowups
    std::vector<std::pair<std::chrono::milliseconds, std::string>> slowest;
};

[[nodiscard]] auto run_campaign(const harness&                        h,
                                const std::vector<fuzz_case>&         programs,
                                corpus&                               evolving,
                                u64                                   seed,
                                std::chrono::steady_clock::time_point deadline) -> campaign_result;

} // namespace ghoti::tests::fuzz
