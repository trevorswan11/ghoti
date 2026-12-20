#pragma once

#include <algorithm>
#include <cctype>
#include <concepts>
#include <filesystem>
#include <functional>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/error.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"

namespace ghoti::tests::helpers {

constexpr std::string_view TEST_FILENAME{"test.gh"};

struct mock_file {
    std::string_view               path;
    std::string_view               source;
    stdx::option<std::string_view> name{}; // NOLINT
};

// Checks AstGen's diagnostics for `input` against `expected`, in any order (helpers/uir.cc)
auto check_astgen_against(std::string_view                  input,
                          const std::vector<mock_file>&     imports,
                          gsl::span<const sema::diagnostic> expected) -> void;

struct sema_test_context {
    stdx::box<mod::memory_loader> loader;
    mod::module_manager           manager;
    sema::context                 sema_ctx;
    mod::module_t&                root_mod;
    // What a fresh manager needs to load the same program again, for Sema
    std::filesystem::path                                      root_path;
    std::vector<std::pair<std::string, std::filesystem::path>> libraries;
    // The Sema analysis the emit helpers built the program from, which its GIR points into
    stdx::option<stdx::box<analyzed_program>> program;

    // The root is automatically added to the internal loader and can be immediately analyzed
    explicit sema_test_context(const std::vector<mock_file>&  imports,
                               const std::filesystem::path&   root_path,
                               std::string_view               input,
                               std::ostream&                  error_stream  = std::cerr,
                               stdx::option<std::string_view> target_triple = stdx::none);
    MAKE_MOVE_CONSTRUCTABLE_ONLY(sema_test_context)

    template <sema::types::mutability_modifiers Mutability = sema::types::mut::CONSTANT,
              typename... Markers>
    [[nodiscard]] auto get_type(sema::type_kind kind, Markers&&... markers) -> auto& {
        // A builtin kind is resolved, as one Sema hasn't made yet has no data to read
        auto& type{*sema_ctx.pool[{kind, Mutability, std::forward<Markers>(markers)...}]};
        if constexpr (sizeof...(Markers) == 0) {
            if (!type.is_resolved()) { type.template resolve<sema::types::builtin_type>(); }
        }
        return type;
    }

    // The pooled `iN` / `uN` integer type, resolved, since one Sema hasn't made yet has no width
    template <sema::types::mutability_modifiers Mutability = sema::types::mut::CONSTANT>
    [[nodiscard]] auto get_int_type(u16 bits, bool is_signed) -> auto& {
        return sema_ctx.get_int(bits, is_signed, Mutability);
    }
};

using ctx_idx_pair = std::pair<stdx::box<sema_test_context>, usize>;

// A parsed program the emit helpers build through Sema, without analyzing it yet
[[nodiscard]] auto program(std::string_view               input,
                           const std::vector<mock_file>&  imports       = {},
                           stdx::option<std::string_view> target_triple = stdx::none)
    -> stdx::box<sema_test_context>;

// Checks that Sema accepts all of `input`, analyzed as a test build when `testing`
auto expect_accepted(std::string_view               input,
                     const std::vector<mock_file>&  imports       = {},
                     stdx::option<std::string_view> target_triple = stdx::none,
                     bool                           testing       = true) -> void;

// `program`, after checking that Sema accepts all of it
[[nodiscard]] auto checked_program(std::string_view               input,
                                   const std::vector<mock_file>&  imports       = {},
                                   stdx::option<std::string_view> target_triple = stdx::none,
                                   bool testing = true) -> stdx::box<sema_test_context>;

// Checks that Sema reports exactly `expected`, matched by code and message in any order
auto expect_diagnostics_in(std::string_view                  source,
                           const std::vector<mock_file>&     imports,
                           gsl::span<const sema::diagnostic> expected,
                           stdx::option<std::string_view>    target_triple = stdx::none) -> void;

template <std::same_as<sema::diagnostic>... Ds>
auto expect_diagnostics(std::string_view              source,
                        const std::vector<mock_file>& imports,
                        Ds&&... expected_diagnostics) -> void {
    const std::vector<sema::diagnostic> expected{std::forward<Ds>(expected_diagnostics)...};
    expect_diagnostics_in(source, imports, expected);
}

template <std::same_as<sema::diagnostic>... Ds>
auto expect_diagnostics(std::string_view source, Ds&&... expected_diagnostics) -> void {
    expect_diagnostics(source, {}, std::forward<Ds>(expected_diagnostics)...);
}

// `source`'s diagnostics from analyzing it the way a test build does, everything included
[[nodiscard]] auto analysis_diagnostics(std::string_view               source,
                                        const std::vector<mock_file>&  imports       = {},
                                        stdx::option<std::string_view> target_triple = stdx::none,
                                        bool testing = true) -> program_diagnostics;

// Analyzes `source` and expects a compile error, which the context's root module then holds
auto expect_compile_error(std::string_view source) -> ctx_idx_pair;

struct cfg_outcome {
    std::vector<sema::error> codes;
    std::vector<std::string> messages;

    [[nodiscard]] auto has_code(sema::error code) const -> bool {
        return std::ranges::contains(codes, code);
    }

    // For text the program itself wrote, like a `@compileError` message: wording is not checked
    [[nodiscard]] auto any_message_contains(std::string_view needle) const -> bool {
        return std::ranges::any_of(messages,
                                   [&](const auto& message) { return message.contains(needle); });
    }
};

// The name written where `diag` starts in `source`, which says what it reports on
[[nodiscard]] inline auto name_at(std::string_view source, const sema::diagnostic& diag)
    -> std::string {
    const auto at{UNWRAP(diag.location())};
    usize      start{0};
    for (usize line{0}; line < at.line; ++line) { start = source.find('\n', start) + 1; }
    start += at.column;
    usize end{start};
    while (end < source.size() &&
           (std::isalnum(static_cast<unsigned char>(source[end])) != 0 || source[end] == '_')) {
        ++end;
    }
    return std::string{source.substr(start, end - start)};
}

// Analyzes `input` and collects every diagnostic, which includes AstGen's `@cfg` errors
[[nodiscard]] auto run_cfg(std::string_view input, const std::vector<mock_file>& imports = {})
    -> cfg_outcome;
[[nodiscard]] auto resolver_error_codes(std::string_view              src,
                                        const std::vector<mock_file>& imports = {})
    -> std::vector<sema::error>;
[[nodiscard]] auto
raised(std::string_view src, sema::error code, const std::vector<mock_file>& imports = {}) -> bool;

struct resolve_result {
    std::vector<sema::error> codes;
    std::vector<std::string> messages;

    [[nodiscard]] auto has_code(sema::error code) const -> bool {
        return std::ranges::contains(codes, code);
    }
    // For text the program itself wrote, like a `@compileError` message: wording is not checked
    [[nodiscard]] auto message_contains(std::string_view needle) const -> bool;
};

[[nodiscard]] auto resolve_diags(std::string_view src) -> resolve_result;
// Every diagnostic from all of sema, type checking included
[[nodiscard]] auto type_check_diags(std::string_view              src,
                                    const std::vector<mock_file>& imports = {}) -> resolve_result;
[[nodiscard]] auto resolve_diags_for_target(std::string_view src, std::string_view target_triple)
    -> resolve_result;

} // namespace ghoti::tests::helpers
