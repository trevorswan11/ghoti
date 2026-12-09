#include <algorithm>
#include <filesystem>
#include <iostream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto std_entry() -> std::filesystem::path {
    const auto entry{UNWRAP(get_env_path("GHOTI_STDLIB"))};
    return std::filesystem::weakly_canonical(entry);
}

// Every identifier token of each std module the entry reaches, with the module it's in
template <typename Visit>
auto for_each_identifier(const mod::module_manager&   manager,
                         const std::filesystem::path& std_dir,
                         Visit&&                      visit) -> void {
    for (const auto& [path, module] : manager) {
        if (!path_utils::is_within(path, std_dir)) { continue; }
        syntax::lexer lexer{std::string_view{module->source}};
        for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
             token = lexer.advance()) {
            if (token.type != syntax::token_type_t::IDENT) { continue; }
            visit(*module, token);
        }
    }
}

[[nodiscard]] auto diagnostic_count(const mod::module_manager& manager) -> usize {
    usize count{0};
    for (const auto& [path, module] : manager) { count += lsp::to_lsp_diagnostics(*module).size(); }
    return count;
}

// The text of `span` in `text`
[[nodiscard]] auto text_of(std::string_view text, source_span span) -> std::string_view {
    const auto start{lsp::offset_of(text, span.start)};
    return stdx::string::substr(text, start, lsp::offset_of(text, span.end) - start);
}

// `rename` applied to the sources it touches
[[nodiscard]] auto renamed_sources(const mod::module_manager& manager,
                                   const lsp::rename_target&  rename,
                                   std::string_view           new_name)
    -> std::vector<std::pair<std::filesystem::path, std::string>> {
    ankerl::unordered_dense::map<std::string, std::vector<source_span>> spans_by_file;
    spans_by_file[path_utils::display(rename.definition.path)].emplace_back(rename.definition.span);
    for (const auto& ref : rename.references) {
        auto& spans{spans_by_file[path_utils::display(ref.path)]};
        if (std::ranges::find(spans, ref.span) == spans.end()) { spans.emplace_back(ref.span); }
    }

    std::vector<std::pair<std::filesystem::path, std::string>> out;
    for (const auto& [path, module] : manager) {
        const auto spans{spans_by_file.find(path_utils::display(path))};
        if (spans == spans_by_file.end()) { continue; }
        std::string text{std::string_view{module->source}};
        auto        ordered{spans->second};
        // Last first, so each replacement leaves the earlier offsets alone
        std::ranges::sort(ordered, [](const source_span& a, const source_span& b) {
            return a.start.line != b.start.line ? a.start.line > b.start.line
                                                : a.start.column > b.start.column;
        });
        for (const auto& span : ordered) {
            const auto start{lsp::offset_of(text, span.start)};
            text.replace(start, lsp::offset_of(text, span.end) - start, new_name);
        }
        out.emplace_back(path, std::move(text));
    }
    return out;
}

} // namespace

TEST_CASE("hover and definition answer every std identifier without throwing", "[.lsp-std]") {
    const auto          entry{std_entry()};
    mod::overlay_loader loader;
    auto                session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    DISCARD(UNWRAP(session->analyze(entry)));
    const auto& manager{session->get_manager()};

    usize                    identifiers{0};
    std::vector<std::string> mismatches;
    for_each_identifier(
        manager, entry.parent_path(), [&](const mod::module_t& module, const auto& token) {
            ++identifiers;
            const source_location at{token.line, token.column};
            DISCARD(lsp::hover_at({.manager = &manager, .ctx = &session->get_ctx()}, module, at));
            const auto definition{lsp::definition_location_at(module, at)};
            if (!definition) { return; }

            for (const auto& [path, owner] : manager) {
                if (path != definition->path) { continue; }
                const auto named{text_of(std::string_view{owner->source}, definition->span)};
                if (named != token.slice) {
                    mismatches.emplace_back(fmt::format("{}:{}:{} `{}` goes to `{}`",
                                                        path_utils::display(module.path),
                                                        token.line + 1,
                                                        token.column + 1,
                                                        token.slice,
                                                        named));
                }
            }
        });

    CHECK(identifiers > 0);
    // The first few, which is enough to see the pattern
    constexpr usize SHOWN{40};
    INFO(fmt::format("{} of {} identifiers go elsewhere, among them:\n{}",
                     mismatches.size(),
                     identifiers,
                     fmt::join(mismatches | std::views::take(SHOWN), "\n")));
    CHECK(mismatches.empty());
}

TEST_CASE("renaming a sample of std declarations adds no diagnostics", "[.lsp-std]") {
    const auto entry{std_entry()};

    mod::overlay_loader baseline_loader;
    auto                baseline{stdx::make_box<lsp::analysis_session>(baseline_loader, std::cerr)};
    DISCARD(UNWRAP(baseline->analyze(entry)));
    const auto& manager{baseline->get_manager()};
    const auto  expected{diagnostic_count(manager)};

    // Each symbol once, by where it's declared
    struct candidate {
        gsl::not_null<const mod::module_t*> module;
        source_location                     at;
    };
    std::vector<candidate>                                        candidates;
    ankerl::unordered_dense::set<located_span, located_span_hash> seen;
    for_each_identifier(
        manager, entry.parent_path(), [&](const mod::module_t& module, const auto& token) {
            const source_location at{token.line, token.column};
            const auto            definition{lsp::definition_location_at(module, at)};
            if (definition && seen.insert(*definition).second) {
                candidates.emplace_back(&module, at);
            }
        });
    REQUIRE_FALSE(candidates.empty());

    // An even sample of as many as GHOTI_LSP_STD_RENAMES asks for, from the symbols the guard
    // accepts. The step leaves room for the ones it refuses
    const auto wanted{
        get_env("GHOTI_LSP_STD_RENAMES")
            .and_then([](std::string_view envvar) { return string_utils::parse_int<u32>(envvar); })
            .value_or(40)};
    constexpr usize REFUSED_SHARE{4};
    const auto      step{
        std::max<usize>(1, candidates.size() / std::max<usize>(1, wanted * REFUSED_SHARE))};
    const lsp::reference_index references{manager};
    usize                      renamed{0};
    for (usize i{0}; i < candidates.size() && renamed < wanted; i += step) {
        const auto target{lsp::rename_target_at(
            manager, references, *candidates[i].module, candidates[i].at, [](const auto&) {
                return true;
            })};
        if (!target) { continue; }
        ++renamed;
        const auto& rename{*target};
        INFO(fmt::format("renaming `{}` declared at {}:{}",
                         rename.name,
                         path_utils::display(rename.definition.path),
                         rename.definition.span.start.line + 1));

        mod::overlay_loader loader;
        for (const auto& [path, text] : renamed_sources(manager, rename, "zz_renamed")) {
            REQUIRE(loader.add(path, text));
        }
        auto session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        DISCARD(UNWRAP(session->analyze(entry)));
        CHECK(diagnostic_count(session->get_manager()) == expected);
    }
}

} // namespace ghoti::tests
