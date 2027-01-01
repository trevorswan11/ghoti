#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "helpers/fuzz.hh"
#include "helpers/fuzz_lsp.hh"
#include "helpers/fuzz_reduce.hh"
#include "helpers/fuzz_syntax.hh"
#include "support/string_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view PROGRAM{R"(const S = struct { x: i32 };

pub const main = fn(): i32 {
    let s: S = .{ .x = 1 + 2 };
    if (s.x > 2) { return s.x; }
    return 0;
};
)"};

[[nodiscard]] auto with_hits(u32 edges, std::vector<fuzz::coverage::edge_hit> hits)
    -> fuzz::coverage {
    return {.edges = edges, .hits = std::move(hits)};
}

} // namespace

TEST_CASE("Coverage maps count each edge's hit buckets once") {
    fuzz::coverage_map map;
    CHECK(map.merge(with_hits(8, {{1, 1}, {2, 5}})) == 2);
    CHECK(map.edges_reached() == 2);

    // The same buckets again add nothing, a new bucket on a known edge adds one
    CHECK(map.novelty(with_hits(8, {{1, 1}, {2, 6}})) == 0);
    CHECK(map.merge(with_hits(8, {{1, 2}, {2, 7}})) == 1);
    CHECK(map.edges_reached() == 2);

    CHECK(map.merge(with_hits(8, {{3, 200}, {4, 0}})) == 1);
    CHECK(map.edges_reached() == 3);
}

TEST_CASE("Coverage files read back as edge hits") {
    const tempfile file{"run.cov"};
    {
        std::ofstream out{file.path, std::ios::binary};
        const u32     edges{10};
        out.write(reinterpret_cast<const char*>(&edges), sizeof(edges));
        for (const u32 edge : {3U, 7U}) {
            out.write(reinterpret_cast<const char*>(&edge), sizeof(edge));
            out.put(static_cast<char>(edge));
        }
    }
    const auto cov{fuzz::read_coverage(file.path)};
    REQUIRE(cov);
    CHECK(cov->edges == 10);
    REQUIRE(cov->hits.size() == 2);
    CHECK(cov->hits[1].edge == 7);
    CHECK(cov->hits[1].hits == 7);
    CHECK_FALSE(fuzz::read_coverage(file.path.parent_path() / "missing.cov"));
}

TEST_CASE("Node spans cut out each node's own text") {
    const auto spans{fuzz::node_spans(PROGRAM)};
    REQUIRE_FALSE(spans.empty());

    std::vector<std::string_view> texts;
    texts.reserve(spans.size());
    for (const auto& span : spans) {
        texts.emplace_back(stdx::string::substr(PROGRAM, span.begin, span.end - span.begin));
    }
    CHECK(std::ranges::contains(texts, std::string_view{"1 + 2"}));
    CHECK(std::ranges::contains(texts, std::string_view{"return s.x;"}));
    CHECK(std::ranges::contains(texts, std::string_view{"const S = struct { x: i32 };"}));

    const auto declarations{std::ranges::count_if(
        spans, [](const auto& s) { return s.kind == fuzz::fragment_kind::DECLARATION; })};
    CHECK(declarations == 2);
}

TEST_CASE("Syntax mutations edit nodes and repeat from their seed") {
    const auto          spans{fuzz::node_spans(PROGRAM)};
    fuzz::fragment_pool pool;
    pool.add(PROGRAM, spans);
    CHECK(pool.size() > 0);

    std::mt19937_64 first{11};
    std::mt19937_64 again{11};
    usize           changed{0};
    for (usize i{0}; i < 64; ++i) {
        const auto mutant{fuzz::mutate_syntax(PROGRAM, spans, pool, first)};
        CHECK(mutant == fuzz::mutate_syntax(PROGRAM, spans, pool, again));
        if (mutant != PROGRAM) { ++changed; }
    }
    CHECK(changed > 32);
    // Some give it regions, whose syntax nothing else here would write
    usize regions{0};
    for (usize i{0}; i < 256; ++i) {
        regions += fuzz::mutate_syntax(PROGRAM, spans, pool, first).contains("'a") ? 1U : 0U;
    }
    CHECK(regions > 0);
    CHECK(fuzz::mutate_syntax(PROGRAM, {}, pool, first) == PROGRAM);
}

TEST_CASE("A case asks for no more compile-time work than it has time for") {
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit(4294967296); x = 4294967296;") ==
          "@setEvalUnrollLimit(10000); x = 4294967296;");
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit( 99999999999999999999 )") ==
          "@setEvalUnrollLimit(10000)");
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit ( 99999 );") ==
          "@setEvalUnrollLimit (10000);");
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit(99999 // )\n); f();") ==
          "@setEvalUnrollLimit(10000); f();");
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit(5 // )\n); f();") ==
          "@setEvalUnrollLimit(5 // )\n); f();");
    // So does one written in parts, or that only the compiler could work out
    for (const auto* limit : {"0x7fffffff", "4_294_967_296", "1 << 31", "@as(u32, 99999)", "N"}) {
        CAPTURE(limit);
        CHECK(fuzz::with_affordable_limits(fmt::format("@setEvalUnrollLimit({}); f();", limit)) ==
              "@setEvalUnrollLimit(10000); f();");
    }
    CHECK(fuzz::with_affordable_limits("@setEvalUnrollLimit(5000);") ==
          "@setEvalUnrollLimit(5000);");
}

TEST_CASE("Corpus mutants come from its entries") {
    fuzz::corpus evolving{std::filesystem::temp_directory_path() / "ghoti-fuzz-test-corpus"};
    evolving.add({"seed", std::string{PROGRAM}}, 3, false);
    CHECK(evolving.size() == 1);

    std::mt19937_64 rng{5};
    usize           released{0};
    for (usize i{0}; i < 32; ++i) {
        const auto mutant{evolving.mutant(rng, "m")};
        if (fuzz::is_release_case(mutant.name)) { ++released; }
    }
    CHECK(released > 0);
    CHECK(released < 32);
}

TEST_CASE("Language server scripts are framed sessions") {
    fuzz::fragment_pool pool;
    pool.add(PROGRAM, fuzz::node_spans(PROGRAM));
    std::mt19937_64 rng{3};
    const auto      script{fuzz::lsp_script(PROGRAM, "file:///x.gh", pool, rng)};

    // Every body is exactly as long as its header says
    usize       at{0};
    usize       messages{0};
    std::string last;
    while (at < script.size()) {
        const std::string_view script_view{script};
        REQUIRE(stdx::string::substr(script_view, at).starts_with("Content-Length: "));
        const auto header_end{script.find("\r\n\r\n", at)};
        REQUIRE(header_end != std::string::npos);
        const auto length{UNWRAP(string_utils::parse_int<usize>(
            stdx::string::substr(script_view, at + 16, header_end - at - 16)))};
        last = stdx::string::substr(script, header_end + 4, length);
        at   = header_end + 4 + length;
        ++messages;
    }
    CHECK(at == script.size());
    CHECK(messages >= 7);
    CHECK(script.contains(R"("method":"initialize")"));
    CHECK(script.contains(R"("method":"shutdown")"));
    CHECK(last.contains(R"("method":"exit")"));
}

TEST_CASE("Language server scripts split into messages a reducer can edit") {
    fuzz::fragment_pool pool;
    pool.add(PROGRAM, fuzz::node_spans(PROGRAM));
    std::mt19937_64 rng{3};
    const auto      script{fuzz::lsp_script(PROGRAM, "file:///x.gh", pool, rng)};
    const auto      messages{fuzz::split_session(script)};
    REQUIRE(messages.size() >= 7);
    std::string joined;
    for (const auto& message : messages) { joined += message; }
    CHECK(joined == script);

    // The `didOpen` carries the whole program, which can be swapped for another text
    const auto open{messages[2]};
    REQUIRE(fuzz::document_text(open) == std::string{PROGRAM});
    const auto swapped{fuzz::with_document_text(open, "const x = 1;")};
    CHECK(fuzz::document_text(swapped) == std::string{"const x = 1;"});
    CHECK(fuzz::split_session(swapped).size() == 1);
    CHECK_FALSE(fuzz::document_text(messages.front()));
}

TEST_CASE("A multi-change edit offers each change dropped") {
    const std::string body{
        R"({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"file:///x.gh","version":2},"contentChanges":[{"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":0}},"text":"a"},{"range":{"start":{"line":0,"character":1},"end":{"line":0,"character":1}},"text":"b"}]}})"};
    const auto message{fmt::format("Content-Length: {}\r\n\r\n{}", body.size(), body)};
    const auto fewer{fuzz::without_one_change(message)};
    REQUIRE(fewer.size() == 2);
    CHECK(fewer[0].contains(R"("text":"b")"));
    CHECK_FALSE(fewer[0].contains(R"("text":"a")"));
    CHECK(fewer[1].contains(R"("text":"a")"));
    CHECK(fuzz::without_one_change(fewer[0]).empty());
    CHECK_FALSE(fuzz::document_text(message));
}

TEST_CASE("Removing units keeps only the ones a failure needs") {
    const std::vector<std::string> units{"a", "b", "BUG", "c", "d", "e", "f", "g"};
    const auto                     kept{fuzz::remove_units(
        units,
        [](const std::vector<std::string>& candidates) -> stdx::option<usize> {
            for (usize i{0}; i < candidates.size(); ++i) {
                if (candidates[i].contains("BUG")) { return i; }
            }
            return stdx::none;
        },
        std::chrono::steady_clock::now() + std::chrono::minutes{1})};
    CHECK(kept == std::vector<std::string>{"BUG"});
}

} // namespace ghoti::tests
