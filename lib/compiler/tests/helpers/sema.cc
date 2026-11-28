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
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/gir/module.hh" // IWYU pragma: keep
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/symbol.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/error.hh"
#include "helpers/common.hh"

namespace ghoti::tests::helpers {

sema_test_context::sema_test_context(const std::vector<mock_file>&  imports,
                                     const std::filesystem::path&   root_path,
                                     std::string_view               input,
                                     std::ostream&                  error_stream,
                                     stdx::option<std::string_view> target_triple)
    : loader{stdx::make_box<mod::memory_loader>()}, manager{*loader},
      analyzer{manager,
               error_stream,
               false,
               codegen::target_options{.triple_str = target_triple.transform(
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

    pipeline_settings settings{.testing = testing};
    if (target_triple) { settings.target_opts.triple_str = std::string{*target_triple}; }
    auto out{uir_diagnostics(loader, ROOT, settings, libraries)};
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
    const auto same{[](const sema::diagnostic& a, const sema::diagnostic& b) {
        return a.get_error() == b.get_error() && a.get_message() == b.get_message();
    }};
    const bool all_found{std::ranges::all_of(expected, [&](const sema::diagnostic& want) {
        return std::ranges::any_of(found.errors, [&](const auto& got) { return same(got, want); });
    })};
    if (!all_found || found.errors.size() != expected.size()) {
        const auto codes{[](gsl::span<const sema::diagnostic> diags) {
            std::vector<std::string> named;
            for (const auto& d : diags) {
                named.emplace_back(fmt::format(
                    "{}|{}", magic_enum::enum_name(d.get_error()), d.get_message().value_or("")));
            }
            return named;
        }};
        fmt::println("source {}\nexpected {}\nfound {}\nexpected codes {}\nfound codes {}",
                     source,
                     expected,
                     found.errors,
                     fmt::join(codes(expected), "\x1f"),
                     fmt::join(codes(found.errors), "\x1f"));
    }
    CHECK(all_found);
    CHECK(found.errors.size() == expected.size());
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
    for (const auto& m : messages) {
        if (m.contains(needle)) { return true; }
    }
    return false;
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
