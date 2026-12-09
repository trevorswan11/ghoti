#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Where a token sits, roughly: what the coverage is reported by
enum class token_place : u8 {
    NAME,
    MEMBER,
    TYPE,
    BUILTIN,
};

constexpr std::array PLACE_NAMES{"name", "member after `.`", "type after `:`", "builtin"};

struct tally {
    usize tokens{0};
    usize hovered{0};
    usize defined{0};
    // The tokens nothing answered on, shown with `-s` to say what to index next
    std::vector<std::string> unhovered{};
    std::vector<std::string> undefined{};

    [[nodiscard]] auto hover_percent() const -> usize {
        return tokens == 0 ? 100 : hovered * 100 / tokens;
    }
    [[nodiscard]] auto definition_percent() const -> usize {
        return tokens == 0 ? 100 : defined * 100 / tokens;
    }
};

// The least each place answers today. Raise a floor when coverage improves; never lower one
struct floors {
    usize hover;
    usize definition;
};

constexpr std::array FLOORS{
    floors{.hover = 94, .definition = 100},  // name
    floors{.hover = 100, .definition = 100}, // member
    floors{.hover = 73, .definition = 100},  // type
    floors{.hover = 100, .definition = 0},   // builtin
};

} // namespace

TEST_CASE("hover and go-to-def answer on the probe's identifiers at least as often as before") {
    const auto path{std::filesystem::weakly_canonical("lib/driver/tests/data/lsp/probe/probe.gh")};
    mod::overlay_loader loader;
    auto                session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto          module{UNWRAP(session->analyze(path))};

    std::array<tally, PLACE_NAMES.size()> tallies{};
    syntax::lexer                         lexer{std::string_view{module->source}};
    auto                                  previous{syntax::token_type_t::END};
    for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
         previous = token.type, token = lexer.advance()) {
        using enum syntax::token_type_t;
        if (token.type != IDENT && token.type != BUILTIN) { continue; }
        const auto place{token.type == BUILTIN ? token_place::BUILTIN
                         : previous == DOT     ? token_place::MEMBER
                         : previous == COLON   ? token_place::TYPE
                                               : token_place::NAME};

        const source_location at{token.line, token.column};
        auto&                 counts{tallies[static_cast<usize>(place)]};
        const auto spelled{fmt::format("{}:{} {}", token.line + 1, token.column + 1, token.slice)};
        ++counts.tokens;
        if (lsp::hover_at(
                {.manager = &session->get_manager(), .ctx = &session->get_ctx()}, *module, at)) {
            ++counts.hovered;
        } else {
            counts.unhovered.emplace_back(spelled);
        }
        if (lsp::definition_location_at(*module, at)) {
            ++counts.defined;
        } else {
            counts.undefined.emplace_back(spelled);
        }
    }

    for (usize i{0}; i < tallies.size(); ++i) {
        const auto& counts{tallies[i]};
        INFO(fmt::format("{}: {} tokens, hover {}%, definition {}%",
                         PLACE_NAMES[i],
                         counts.tokens,
                         counts.hover_percent(),
                         counts.definition_percent()));
        INFO(fmt::format("no hover: {}", fmt::join(counts.unhovered, ", ")));
        INFO(fmt::format("no definition: {}", fmt::join(counts.undefined, ", ")));
        CHECK(counts.tokens > 0);
        CHECK(counts.hover_percent() >= FLOORS[i].hover);
        CHECK(counts.definition_percent() >= FLOORS[i].definition);
    }
}

} // namespace ghoti::tests
