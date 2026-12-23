#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/cfg_hints.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// No target has one-bit pointers, so a predicate on them is false wherever the tests run
constexpr std::string_view SOURCE{"@cfg (ptr_bits == 1) {\n"
                                  "    pub const never = 1;\n"
                                  "} else {\n"
                                  "    pub const always = 2;\n"
                                  "}\n"
                                  "@cfg (ptr_bits != 1) {\n"
                                  "    pub const kept = 3;\n"
                                  "} else @cfg (ptr_bits == 2) {\n"
                                  "    pub const dropped = 4;\n"
                                  "} else {\n"
                                  "    pub const last = 5;\n"
                                  "}\n"
                                  "@cfg (ptr_bits == 1) {\n"
                                  "    pub const alone = 6;\n"
                                  "}\n"
                                  "pub const plain = 7;\n"};

// The first line of each hint's range, in order
[[nodiscard]] auto hinted_lines(lsp::json_view hints) -> std::vector<usize> {
    std::vector<usize> lines;
    for (const auto hint : hints) {
        lines.emplace_back(read<usize>(hint["range"]["start"]["line"]));
    }
    return lines;
}

} // namespace

TEST_CASE("each @cfg arm the configuration leaves out gets a hint that fades it") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"cfg_hints.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto hints = lsp::inactive_cfg_hints(*module, session->get_ctx());
    INFO(hints.dump());
    // The first chain's first arm, the second chain's last two, and a chain with no arm taken
    CHECK(hinted_lines(hints) == std::vector<usize>{1, 8, 10, 13});
    for (const auto hint : hints) {
        CHECK(read<i32>(hint["severity"]) == 4);
        CHECK(read<i32>(hint["tags"][0]) == 1);
        CHECK(hint.value("code", "") == "INACTIVE_CFG_ARM");
    }
    // An arm is faded from its first item to its closing brace
    CHECK(read<usize>(hints[0]["range"]["start"]["character"]) == 4);
    CHECK(read<usize>(hints[0]["range"]["end"]["line"]) == 2);
}

TEST_CASE("ghoti lsp sends the hints with an open document's diagnostics, and for no other file") {
    const auto  uri{lsp_session::document_uri("session_cfg_hints.gh")};
    lsp_session session;
    session.open(uri, SOURCE);
    const auto diagnostics = session.diagnostics(uri);
    INFO(diagnostics.dump());
    CHECK(hinted_lines(diagnostics) == std::vector<usize>{1, 8, 10, 13});

    // Once every arm is taken there is nothing to fade
    session.change(uri, "@cfg (ptr_bits != 1) {\n    pub const kept = 3;\n}\n");
    CHECK(session.diagnostics(uri).empty());
}

TEST_CASE("a declaration or import its own @[cfg] leaves out is faded whole") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"cfg_attribute_hints.gh"};
    CHECK(loader.add(path,
                     "@[cfg(ptr_bits == 1)] import \"gone.gh\" as gone;\n"
                     "@[cfg(ptr_bits != 1)] pub const kept = 1;\n"
                     "@[cfg(ptr_bits == 1)]\n"
                     "pub const dropped = fn(): i32 {\n"
                     "    return 2;\n"
                     "};\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto hints = lsp::inactive_cfg_hints(*module, session->get_ctx());
    INFO(hints.dump());
    REQUIRE(hints.size() == 2);
    std::vector<usize> ends;
    for (const auto hint : hints) { ends.emplace_back(read<usize>(hint["range"]["end"]["line"])); }
    std::ranges::sort(ends);
    CHECK(ends == std::vector<usize>{0, 5});
}

TEST_CASE("a file its own @cfg(...); leaves out is faded whole, and reports no errors") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"cfg_file_hints.gh"};
    CHECK(loader.add(path,
                     "@cfg (ptr_bits == 1);\n"
                     "\n"
                     "import \"missing.gh\" as missing;\n"
                     "pub const broken: i32 = no_such_name;\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto hints = lsp::inactive_cfg_hints(*module, session->get_ctx());
    INFO(hints.dump());
    REQUIRE(hints.size() == 1);
    CHECK(read<usize>(hints[0]["range"]["start"]["line"]) == 2);
    CHECK(read<usize>(hints[0]["range"]["end"]["line"]) == 3);
}

TEST_CASE("an impl its own @[cfg] leaves out is faded whole") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"cfg_impl_hints.gh"};
    CHECK(loader.add(path,
                     "const P = struct { a: i32 };\n"
                     "@[cfg(ptr_bits == 1)] impl P {\n"
                     "    pub const get = fn(self): i32 { return self.a; };\n"
                     "}\n"
                     "@[cfg(ptr_bits != 1)] impl P {}\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto hints = lsp::inactive_cfg_hints(*module, session->get_ctx());
    INFO(hints.dump());
    REQUIRE(hints.size() == 1);
    CHECK(read<usize>(hints[0]["range"]["start"]["line"]) == 1);
    CHECK(read<usize>(hints[0]["range"]["end"]["line"]) == 3);
}

TEST_CASE("ghoti lsp reads `link_libc` from the C runtime its settings name") {
    constexpr std::string_view source{
        "@cfg (!link_libc) { comptime { @compileError(\"no C library\"); } }\n"};
    const auto uri{lsp_session::document_uri("cfg_link_libc.gh")};
    // The arm is an error where it is kept, and only faded where it is left out
    const auto only_code{[&](lsp_session& session) {
        session.open(uri, source);
        const auto diagnostics = session.diagnostics(uri);
        REQUIRE(diagnostics.size() == 1);
        return read<std::string>(diagnostics[0]["code"]);
    }};

    lsp_session without{{.initialization_options = {{"target", "x86_64-unknown-linux-gnu"}}}};
    CHECK(only_code(without) == "COMPILE_ERROR_REACHED");

    lsp_session with{
        {.initialization_options = {{"target", "x86_64-unknown-linux-gnu"}, {"cRuntime", "libc"}}}};
    CHECK(only_code(with) == "INACTIVE_CFG_ARM");
}

} // namespace ghoti::tests
