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
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "helpers/fuzz.hh"
#include "helpers/fuzz_lsp.hh"
#include "helpers/fuzz_syntax.hh"
#include "support/string_utils.hh"

namespace ghoti::tests::fuzz {

namespace {

// Node edits tried per round, largest first
constexpr usize NODE_CANDIDATES{64};

// The messages a reduced session keeps at each end: the handshake, then shutdown and exit
constexpr usize PINNED_HEAD{2};
constexpr usize PINNED_TAIL{2};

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
        lines.emplace_back(stdx::string::substr(source, start, stop - start));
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
    // https://xuhongxu.com/articles/delta-debugging/ddmin.html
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
                const auto text{stdx::string::substr(source, span.begin, span.end - span.begin)};
                const std::string_view with{span.kind == fragment_kind::EXPRESSION ? "0" : ""};
                if (text == with) { continue; }
                std::string candidate{stdx::string::substr(source, 0, span.begin)};
                candidate += with;
                candidate += stdx::string::substr(source, span.end);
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

// A harness whose failing candidates land in a scratch dir instead of next to the real crashes
[[nodiscard]] auto scratch_for(const harness& h, std::string_view name) -> harness {
    harness scratch{h};
    scratch.cases_dir = h.work_dir / fmt::format("reduce_{}", name);
    std::filesystem::create_directories(scratch.cases_dir);
    return scratch;
}

auto remove_dir(const std::filesystem::path& dir) -> void {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

auto remove_units(std::vector<std::string>              units,
                  const first_failing_fn&               first_failing,
                  std::chrono::steady_clock::time_point deadline) -> std::vector<std::string> {
    return reducer{first_failing, deadline}.remove_chunks(std::move(units));
}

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
    const auto scratch{scratch_for(h, c.name)};
    const auto cleanup{[&] { remove_dir(scratch.cases_dir); }};

    const auto first{scratch.run_one(c)};
    if (!first.is_bug()) {
        cleanup();
        return stdx::none;
    }

    // Candidates keep the release suffix last, since it picks the build mode
    const auto             target{signature(first.result)};
    const std::string_view name{c.name};
    const auto             release{is_release_case(name)};
    const auto base{release ? stdx::string::substr(name, 0, name.size() - RELEASE_SUFFIX.size())
                            : name};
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

auto reduce_session(const harness&                        h,
                    std::string_view                      name,
                    std::string_view                      script,
                    std::chrono::steady_clock::time_point deadline) -> stdx::option<std::string> {
    const auto scratch{scratch_for(h, name)};
    const auto cleanup{[&] { remove_dir(scratch.cases_dir); }};
    const auto first{run_lsp(scratch, name, script)};
    if (!is_compiler_bug(first)) {
        cleanup();
        return stdx::none;
    }

    const auto       target{signature(first)};
    usize            next{0};
    first_failing_fn first_failing{
        [&](const std::vector<std::string>& candidates) -> stdx::option<usize> {
            for (usize i{0}; i < candidates.size(); i += scratch.jobs) {
                const auto           count{std::min(candidates.size() - i, scratch.jobs)};
                const auto           from{std::exchange(next, next + count)};
                std::vector<outcome> runs(count);
                for_each_parallel(count, scratch.jobs, [&](usize j) {
                    runs[j] =
                        run_lsp(scratch, fmt::format("{}_m{}", name, from + j), candidates[i + j]);
                });
                for (usize j{0}; j < count; ++j) {
                    if (is_compiler_bug(runs[j]) && signature(runs[j]) == target) { return i + j; }
                }
                if (std::chrono::steady_clock::now() >= deadline) { break; }
            }
            return stdx::none;
        }};

    // The handshake and the shutdown stay, so every candidate is a session the server finishes
    auto messages{split_session(script)};
    if (messages.size() <= PINNED_HEAD + PINNED_TAIL) {
        cleanup();
        return std::string{script};
    }
    const std::vector<std::string> head{messages.begin(),
                                        messages.begin() + static_cast<isize>(PINNED_HEAD)};
    const std::vector<std::string> tail{messages.end() - static_cast<isize>(PINNED_TAIL),
                                        messages.end()};
    std::vector<std::string>       middle{messages.begin() + static_cast<isize>(PINNED_HEAD),
                                          messages.end() - static_cast<isize>(PINNED_TAIL)};
    const auto                     session_of{[&](const std::vector<std::string>& part) {
        return concat(head) + concat(part) + concat(tail);
    }};

    // Candidates for one message, each tried as the session with that message replaced
    const auto replacing{[&](usize at) -> first_failing_fn {
        return [&, at](const std::vector<std::string>& candidates) {
            std::vector<std::string> sessions;
            for (const auto& candidate : candidates) {
                auto part{middle};
                part[at] = candidate;
                sessions.emplace_back(session_of(part));
            }
            return first_failing(sessions);
        };
    }};

    const auto out_of_time{[&] { return std::chrono::steady_clock::now() >= deadline; }};
    for (auto size{session_of(middle).size()}, before{size + 1}; size < before && !out_of_time();
         size = session_of(middle).size()) {
        before = size;
        middle = remove_units(
            std::move(middle),
            [&](const std::vector<std::string>& candidates) {
                std::vector<std::string> sessions;
                sessions.reserve(candidates.size());
                for (const auto& candidate : candidates) {
                    sessions.emplace_back(concat(head) + candidate + concat(tail));
                }
                return first_failing(sessions);
            },
            deadline);

        for (usize m{0}; m < middle.size() && !out_of_time(); ++m) {
            for (auto fewer{without_one_change(middle[m])}; !fewer.empty();
                 fewer = without_one_change(middle[m])) {
                const auto found{replacing(m)(fewer)};
                if (!found) { break; }
                middle[m] = std::move(fewer[*found]);
            }
        }

        for (usize m{0}; m < middle.size() && !out_of_time(); ++m) {
            const auto text{document_text(middle[m])};
            if (!text) { continue; }
            const auto message{middle[m]};
            const auto texts_fail{[&](const std::vector<std::string>& texts) {
                std::vector<std::string> candidates;
                candidates.reserve(texts.size());
                for (const auto& t : texts) {
                    candidates.emplace_back(with_document_text(message, t));
                }
                return replacing(m)(candidates);
            }};
            middle[m] = with_document_text(message, reduce_source(*text, texts_fail, deadline));
        }
    }

    cleanup();
    return session_of(middle);
}

} // namespace ghoti::tests::fuzz
