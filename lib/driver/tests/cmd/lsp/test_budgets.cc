#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"

namespace ghoti::tests {

namespace {

// A compile-time count of `n`, which runs a few instructions per step
[[nodiscard]] auto counting(std::string_view n) -> std::string {
    return std::string{"const count = fn(): i32 {\n    @setEvalUnrollLimit(1000000);\n"
                       "    let mut i: i32 = 0;\n    while (i < "} +
           std::string{n} + ") { i += 1; }\n    return i;\n};\npub const total = count();\n";
}

} // namespace

TEST_CASE("ghoti lsp stops a compile-time evaluation past its step limit with one error") {
    lsp_session session{{.initialization_options = {{"comptimeStepLimit", 1'000}}}};
    const auto  uri{lsp_session::document_uri("budget_steps.gh")};
    session.open(uri, counting("5000"));
    const auto diagnostics = session.diagnostics(uri);
    REQUIRE(diagnostics.size() == 1);
    CHECK(read<std::string>(diagnostics[0]["message"]).contains("`comptimeStepLimit`"));
}

TEST_CASE("ghoti lsp stops compile-time allocations past its byte limit with one error") {
    lsp_session session{{.initialization_options = {{"comptimeHeapLimit", 1'000}}}};
    const auto  uri{lsp_session::document_uri("budget_heap.gh")};
    session.open(uri,
                 "const take = fn(n: usize): usize {\n"
                 "    if comptime { _ = @comptimeAlloc(n, 1); }\n"
                 "    return n;\n"
                 "};\n"
                 "pub const small = take(600);\n"
                 "pub const large = take(601);\n");
    const auto diagnostics = session.diagnostics(uri);
    REQUIRE(diagnostics.size() == 1);
    CHECK(read<std::string>(diagnostics[0]["message"]).contains("`comptimeHeapLimit`"));
}

TEST_CASE("ghoti lsp gives compile-time code the seed its settings name") {
    lsp_session session{{.initialization_options = {{"comptimeSeed", 42}}}};
    const auto  uri{lsp_session::document_uri("comptime_seed.gh")};
    session.open(uri,
                 "comptime {\n"
                 "    if (@comptimeSeed() != 42) { @compileError(\"not the setting seed\"); }\n"
                 "}\n");
    CHECK(session.diagnostics(uri).empty());
}

TEST_CASE("ghoti lsp stops an analysis past its time limit, and analyzes the next edit") {
    lsp_session session{
        {.initialization_options = {{"comptimeStepLimit", 0}, {"analysisTimeoutSeconds", 1}}}};
    const auto uri{lsp_session::document_uri("budget_watchdog.gh")};
    session.send_open(uri, counting("100000000"));
    const auto shown = session.await_notification("window/showMessage");
    CHECK(read<std::string>(shown["message"]).starts_with("Analysis ran past 1 s"));

    // With nothing finished to answer from, a query is refused rather than left waiting
    const auto hover = session.request(
        "textDocument/hover",
        {{"textDocument", {{"uri", uri}}}, {"position", {{"line", 0}, {"character", 7}}}});
    CHECK(hover.contains("error"));

    session.change(uri, "pub const total: i32 = true;\n");
    CHECK(session.diagnostics(uri).size() == 1);
}

} // namespace ghoti::tests
