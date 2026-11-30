#include "helpers/fuzz_reduce.hh"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "helpers/fuzz_syntax.hh"
#include "support/string_utils.hh"

namespace ghoti::tests::fuzz {

namespace {

// Node edits tried per round, largest first
constexpr usize NODE_CANDIDATES{64};

[[nodiscard]] auto concat(const std::vector<std::string>& units) -> std::string {
    std::string out;
    for (const auto& unit : units) { out += unit; }
    return out;
}

[[nodiscard]] auto lines_of(std::string_view source) -> std::vector<std::string> {
    std::vector<std::string> lines;
    usize                    start{0};
    while (start < source.size()) {
        const auto end{source.find('\n', start)};
        const auto stop{end == std::string_view::npos ? source.size() : end + 1};
        lines.emplace_back(source.substr(start, stop - start));
        start = stop;
    }
    return lines;
}

// Tokens with each whitespace run joined to the token before it
[[nodiscard]] auto tokens_of(std::string_view source) -> std::vector<std::string> {
    std::vector<std::string> units;
    for (const auto token : tokenize(source)) {
        if (!units.empty() && string_utils::is_space(token.front())) {
            units.back() += token;
        } else {
            units.emplace_back(token);
        }
    }
    return units;
}

class reducer {
  public:
    reducer(const first_failing_fn& first_failing, std::chrono::steady_clock::time_point deadline)
        : first_failing_{first_failing}, deadline_{deadline} {}

    [[nodiscard]] auto out_of_time() const -> bool {
        return std::chrono::steady_clock::now() >= deadline_;
    }

    // Removes ever smaller chunks of units while the case keeps failing, like ddmin's complements
    [[nodiscard]] auto remove_chunks(std::vector<std::string> units) -> std::vector<std::string> {
        usize parts{2};
        while (units.size() >= 2 && !out_of_time()) {
            const auto               chunk{(units.size() + parts - 1) / parts};
            std::vector<std::string> candidates;
            for (usize from{0}; from < units.size(); from += chunk) {
                const auto  to{std::min(units.size(), from + chunk)};
                std::string kept;
                for (usize u{0}; u < units.size(); ++u) {
                    if (u < from || u >= to) { kept += units[u]; }
                }
                candidates.emplace_back(std::move(kept));
            }
            if (const auto found{first_failing_(candidates)}) {
                const auto from{*found * chunk};
                const auto to{std::min(units.size(), from + chunk)};
                units.erase(units.begin() + static_cast<isize>(from),
                            units.begin() + static_cast<isize>(to));
                parts = std::max<usize>(parts - 1, 2);
            } else if (chunk == 1) {
                break;
            } else {
                parts = std::min(parts * 2, units.size());
            }
        }
        return units;
    }

    // Deletes statements and declarations and replaces expressions with `0`, largest first
    [[nodiscard]] auto simplify_nodes(std::string source) -> std::string {
        while (!out_of_time()) {
            auto spans{node_spans(source)};
            std::ranges::sort(
                spans, std::greater{}, [](const node_span& s) { return s.end - s.begin; });
            std::vector<std::string> candidates;
            for (const auto& span : spans) {
                if (candidates.size() == NODE_CANDIDATES) { break; }
                const auto text{std::string_view{source}.substr(span.begin, span.end - span.begin)};
                const std::string_view with{span.kind == fragment_kind::EXPRESSION ? "0" : ""};
                if (text == with) { continue; }
                std::string candidate{source.substr(0, span.begin)};
                candidate += with;
                candidate += source.substr(span.end);
                candidates.emplace_back(std::move(candidate));
            }
            const auto found{first_failing_(candidates)};
            if (!found) { break; }
            source = std::move(candidates[*found]);
        }
        return source;
    }

  private:
    const first_failing_fn&               first_failing_;
    std::chrono::steady_clock::time_point deadline_;
};

} // namespace

auto reduce_source(std::string                           source,
                   const first_failing_fn&               first_failing,
                   std::chrono::steady_clock::time_point deadline) -> std::string {
    reducer r{first_failing, deadline};
    for (auto before{source.size() + 1}; source.size() < before && !r.out_of_time();) {
        before = source.size();
        source = concat(r.remove_chunks(lines_of(source)));
        source = r.simplify_nodes(std::move(source));
        source = concat(r.remove_chunks(tokens_of(source)));
    }
    return source;
}

auto reduce(const harness& h, const fuzz_case& c, std::chrono::steady_clock::time_point deadline)
    -> stdx::option<fuzz_case> {
    // Candidates that still fail land in a scratch dir instead of next to the real crashes
    harness scratch{h};
    scratch.cases_dir = h.work_dir / fmt::format("reduce_{}", c.name);
    std::filesystem::create_directories(scratch.cases_dir);
    const auto cleanup{[&] {
        std::error_code ec;
        std::filesystem::remove_all(scratch.cases_dir, ec);
    }};

    const auto first{scratch.run_one(c)};
    if (!first.is_bug()) {
        cleanup();
        return stdx::none;
    }

    // Candidates keep the release suffix last, since it picks the build mode
    const auto             target{signature(first.result)};
    const std::string_view name{c.name};
    const auto             release{is_release_case(name)};
    const auto base{release ? name.substr(0, name.size() - RELEASE_SUFFIX.size()) : name};
    const auto suffix{release ? RELEASE_SUFFIX : std::string_view{}};
    usize      next{0};

    const first_failing_fn first_failing{
        [&](const std::vector<std::string>& candidates) -> stdx::option<usize> {
            for (usize i{0}; i < candidates.size(); i += scratch.jobs) {
                std::vector<fuzz_case> batch;
                for (usize j{i}; j < std::min(candidates.size(), i + scratch.jobs); ++j) {
                    batch.push_back({fmt::format("{}_m{}{}", base, next++, suffix), candidates[j]});
                }
                const auto runs{scratch.run_all(batch)};
                for (usize j{0}; j < runs.size(); ++j) {
                    if (runs[j].is_bug() && signature(runs[j].result) == target) { return i + j; }
                }
                if (std::chrono::steady_clock::now() >= deadline) { break; }
            }
            return stdx::none;
        }};
    auto source{reduce_source(c.source, first_failing, deadline)};
    cleanup();
    return fuzz_case{fmt::format("{}.min{}", base, suffix), std::move(source)};
}

} // namespace ghoti::tests::fuzz
