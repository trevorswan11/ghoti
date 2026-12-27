#include "helpers/sema.hh"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>

#include "codegen/target.hh"
#include "fmt/base.h"
#include "gir/module.hh" // IWYU pragma: keep
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "module/memory_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "syntax/error.hh"
#include "target/options.hh"

namespace ghoti::tests::helpers {

auto edited(std::string_view source, gsl::span<const fix_edit> edits) -> std::string {
    const auto            offset_of{[&](source_location at) {
        usize offset{0};
        for (usize line{0}; line < at.line; ++line) { offset = source.find('\n', offset) + 1; }
        return offset + at.column;
    }};
    std::vector<fix_edit> last_first{edits.begin(), edits.end()};
    std::ranges::sort(last_first, std::ranges::greater{}, [&](const fix_edit& edit) {
        return offset_of(edit.span.start);
    });
    std::string out{source};
    for (const auto& edit : last_first) {
        const auto start{offset_of(edit.span.start)};
        out.replace(start, offset_of(edit.span.end) - start, edit.replacement);
    }
    return out;
}

sema_test_context::sema_test_context(const std::vector<mock_file>&  imports,
                                     const std::filesystem::path&   root_path,
                                     std::string_view               input,
                                     std::ostream&                  error_stream,
                                     stdx::option<std::string_view> target_triple)
    : loader{stdx::make_box<mod::memory_loader>()}, manager{*loader},
      sema_ctx{manager,
               error_stream,
               false,
               target::target_options{.triple_str = target_triple.transform(
                                          [](std::string_view s) { return std::string{s}; })}},
      root_mod{[&] -> auto& {
          loader->add(root_path, std::string{input});
          for (const auto& mock : imports) {
              loader->add(mock.path, std::string{mock.source});
              if (mock.name) { REQUIRE(manager.add_library_module(*mock.name, mock.path)); }
          }

          return *UNWRAP(manager.try_get_file_module(root_path));
      }()},
      root_path{root_path} {
    for (const auto& mock : imports) {
        if (mock.name) { libraries.emplace_back(std::string{*mock.name}, mock.path); }
    }
}

auto analysis_diagnostics(std::string_view               source,
                          const std::vector<mock_file>&  imports,
                          stdx::option<std::string_view> target_triple,
                          bool                           testing) -> program_diagnostics {
    constexpr std::string_view ROOT{TEST_FILENAME};
    auto                       owned{stdx::make_box<mod::memory_loader>()};
    auto&                      loader{*owned};
    loader.add(ROOT, std::string{source});
    std::vector<std::pair<std::string, std::filesystem::path>> libraries;
    for (const auto& mock : imports) {
        loader.add(mock.path, std::string{mock.source});
        if (mock.name) { libraries.emplace_back(std::string{*mock.name}, mock.path); }
    }

    analysis_settings settings{.testing = testing};
    if (target_triple) { settings.target_opts.triple_str = std::string{*target_triple}; }
    auto out{diagnostics_of(loader, ROOT, settings, libraries)};
    out.loader.emplace(std::move(owned));
    return out;
}

auto program(std::string_view               input,
             const std::vector<mock_file>&  imports,
             stdx::option<std::string_view> target_triple) -> stdx::box<sema_test_context> {
    auto ctx{
        stdx::make_box<sema_test_context>(imports, TEST_FILENAME, input, std::cerr, target_triple)};
    check_errors<syntax::diagnostics>(ctx->root_mod);
    return ctx;
}

auto expect_accepted(std::string_view               input,
                     const std::vector<mock_file>&  imports,
                     stdx::option<std::string_view> target_triple,
                     bool                           testing) -> void {
    const auto found{analysis_diagnostics(input, imports, target_triple, testing)};
    if (!found.errors.empty()) {
        fmt::println("accepted source {}\nrejected with {}", input, found.errors);
    }
    CHECK(found.errors.empty());
}

auto checked_program(std::string_view               input,
                     const std::vector<mock_file>&  imports,
                     stdx::option<std::string_view> target_triple,
                     bool                           testing) -> stdx::box<sema_test_context> {
    auto ctx{program(input, imports, target_triple)};
    expect_accepted(input, imports, target_triple, testing);
    return ctx;
}

auto expect_diagnostics_in(std::string_view                  source,
                           const std::vector<mock_file>&     imports,
                           gsl::span<const sema::diagnostic> expected,
                           stdx::option<std::string_view>    target_triple) -> void {
    const auto found{analysis_diagnostics(source, imports, target_triple)};
    const gsl::span<const sema::diagnostic> errors{found.errors};
    const bool                              all_found{matches_all(errors, expected)};
    if (!all_found) {
        const auto codes{[](gsl::span<const sema::diagnostic> diags) {
            std::vector<std::string> named;
            for (const auto& d : diags) {
                const auto at{d.location()};
                named.emplace_back(fmt::format("{} at {}",
                                               magic_enum::enum_name(d.get_error()),
                                               at ? fmt::format("{}:{}", at->line, at->column)
                                                  : std::string{"anywhere"}));
            }
            return named;
        }};
        fmt::println("source {}\nfound {}\nexpected codes {}\nfound codes {}",
                     source,
                     found.errors,
                     fmt::join(codes(expected), ", "),
                     fmt::join(codes(found.errors), ", "));
    }
    CHECK(all_found);
}

auto expect_compile_error(std::string_view source) -> ctx_idx_pair {
    auto ctx{stdx::make_box<sema_test_context>(std::vector<mock_file>{}, TEST_FILENAME, source)};
    check_errors<syntax::diagnostics>(ctx->root_mod);
    auto found{analysis_diagnostics(source)};
    CHECK_FALSE(found.errors.empty());
    ctx->root_mod.diagnostics = std::move(found.errors);
    return {std::move(ctx), 0};
}

auto run_cfg(std::string_view input, const std::vector<mock_file>& imports) -> cfg_outcome {
    cfg_outcome out;
    for (const auto& diag : analysis_diagnostics(input, imports).errors) {
        out.codes.emplace_back(diag.get_error());
        out.messages.emplace_back(diag.get_message().value_or(""));
    }
    return out;
}

auto resolver_error_codes(std::string_view src, const std::vector<mock_file>& imports)
    -> std::vector<sema::error> {
    std::vector<sema::error> codes;
    for (const auto& d : analysis_diagnostics(src, imports).errors) {
        codes.emplace_back(d.get_error());
    }
    return codes;
}

auto raised(std::string_view src, sema::error code, const std::vector<mock_file>& imports) -> bool {
    const auto codes{resolver_error_codes(src, imports)};
    return std::ranges::contains(codes, code);
}

auto resolve_result::message_contains(std::string_view needle) const -> bool {
    return std::ranges::any_of(messages, [&](const auto& m) { return m.contains(needle); });
}

namespace {

[[nodiscard]] auto collect_diags(const program_diagnostics& found) -> resolve_result {
    resolve_result out;
    for (const auto& d : found.errors) {
        out.codes.emplace_back(d.get_error());
        if (const auto& msg{d.get_message()}) { out.messages.emplace_back(*msg); }
    }
    return out;
}

} // namespace

[[nodiscard]] auto resolve_diags_for_target(std::string_view src, std::string_view target_triple)
    -> resolve_result {
    return collect_diags(analysis_diagnostics(src, {}, target_triple));
}

[[nodiscard]] auto resolve_diags(std::string_view src) -> resolve_result {
    return collect_diags(analysis_diagnostics(src));
}

[[nodiscard]] auto type_check_diags(std::string_view src, const std::vector<mock_file>& imports)
    -> resolve_result {
    return collect_diags(analysis_diagnostics(src, imports));
}

} // namespace ghoti::tests::helpers
