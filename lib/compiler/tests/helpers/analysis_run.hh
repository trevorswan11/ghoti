#pragma once

#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/dumper.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/sema.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"
#include "helpers/analysis.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "support/test.hh"

namespace ghoti::tests::helpers {

// A Sema run of one program, read back by declaration name
class analysis_run {
  public:
    explicit analysis_run(std::string_view source, const analysis_settings& settings = {})
        : run_{analyze_source(source, settings)} {}

    [[nodiscard]] auto out() const -> const sema::outcome& { return *run_->out; }

    [[nodiscard]] auto messages() const -> std::vector<std::string> {
        std::vector<std::string> found;
        for (const auto& d : out().diagnostics) {
            found.emplace_back(d.get_message().value_or(std::string{}));
        }
        return found;
    }

    [[nodiscard]] auto warnings() const -> std::vector<std::string> {
        std::vector<std::string> found;
        for (const auto& w : out().warnings) {
            found.emplace_back(w.get_message().value_or(std::string{}));
        }
        return found;
    }

    [[nodiscard]] auto warning_codes() const -> std::vector<sema::error> {
        std::vector<sema::error> found;
        for (const auto& w : out().warnings) { found.emplace_back(w.get_error()); }
        return found;
    }

    [[nodiscard]] auto codes() const -> std::vector<sema::error> {
        std::vector<sema::error> found;
        for (const auto& d : out().diagnostics) { found.emplace_back(d.get_error()); }
        return found;
    }

    [[nodiscard]] auto int_value(std::string_view name) const -> i128 {
        const auto& v{pool().value_at(root_index(name))};
        const auto  exact{
            v.data.visit([](i64 x) -> stdx::option<i128> { return i128{x}; },
                         [](u64 x) -> stdx::option<i128> { return static_cast<i128>(x); },
                         [](const auto&) -> stdx::option<i128> { return stdx::none; })};
        return UNWRAP(exact);
    }

    // An integer of any width, spelled in decimal
    [[nodiscard]] auto int_text(std::string_view name) const -> std::string {
        const auto& v{pool().value_at(root_index(name))};
        return v.data.visit([](i64 x) { return fmt::format("{}", x); },
                            [](u64 x) { return fmt::format("{}", x); },
                            [](i128 x) { return big_int{x}.to_string(); },
                            [](u128 x) { return big_int{x}.to_string(); },
                            [](const big_int& x) { return x.to_string(); },
                            [](const auto&) { return std::string{"<not an integer>"}; });
    }

    [[nodiscard]] auto type_name(std::string_view name) const -> std::string {
        const auto index{root_index(name)};
        REQUIRE(pool().is_type(index));
        return run_->ctx->type_display_name(pool().type_at(index));
    }

    // The type a root declaration names
    [[nodiscard]] auto type(std::string_view name) const -> types::type& {
        const auto index{root_index(name)};
        REQUIRE(pool().is_type(index));
        return pool().type_at(index);
    }

    [[nodiscard]] auto gir() const -> std::string {
        REQUIRE(out().succeeded());
        std::ostringstream text;
        gir::dumper{text}.dump(*out().gir);
        return text.str();
    }

    [[nodiscard]] auto pool() const -> ip::pool& { return run_->ctx->pool.intern(); }

  private:
    [[nodiscard]] auto root_index(std::string_view name) const -> ip::index {
        const auto found{out().root_values.find(std::string{name})};
        if (found == out().root_values.end()) { FAIL(fmt::format("'{}' has no value", name)); }
        return found->second;
    }

  private:
    stdx::box<analyzed_program> run_;
};

[[nodiscard]] inline auto analyze_accepted(std::string_view source) -> analysis_run {
    analysis_run run{source};
    if (!run.out().succeeded()) {
        FAIL("Sema reported:\n" << fmt::format("{}", run.out().diagnostics));
    }
    return run;
}

[[nodiscard]] inline auto analyze_rejected(std::string_view source) -> analysis_run {
    analysis_run run{source};
    REQUIRE_FALSE(run.out().diagnostics.empty());
    return run;
}

} // namespace ghoti::tests::helpers
