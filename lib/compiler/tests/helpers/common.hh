#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/module/module.hh"
#include "support/test.hh" // IWYU pragma: export

namespace ghoti::tests::helpers {

using namespace ::ghoti::test;

// Operands for an instruction a test builds by hand, kept in `arena` like an emitted one's
[[nodiscard]] inline auto operands(ghoti::arena& arena, std::initializer_list<gir::value> values)
    -> gsl::span<gir::value> {
    const auto kept{make_uninit_span<gir::value>(arena, values.size())};
    std::ranges::uninitialized_copy(values, kept);
    return {kept.data(), kept.size()};
}

// Checks if the error list is empty, dumping the list's contents otherwise.
template <typename E> auto check_errors(gsl::span<const E> errors) {
    if (!errors.empty()) { fmt::println("{}", errors); }
    REQUIRE(errors.empty());
}

// Checks if the error list is empty, dumping the list's contents otherwise.
template <typename DiagList> auto check_errors(const mod::module_t& module) {
    if (const auto diags{module.diagnostics.as_opt<DiagList>()}) {
        check_errors<typename DiagList::value_type>(*diags);
    }
}

// Whether `found` is the diagnostic a test expects: the same code, starting where the test says
// when it names a place. Messages are wording, so tests leave them alone
template <typename D> [[nodiscard]] auto matches(const D& found, const D& expected) -> bool {
    if constexpr (requires { found.get_error(); }) {
        if (found.get_error() != expected.get_error()) { return false; }
        const auto at{expected.location()};
        return !at || found.location() == at;
    } else {
        return found == expected;
    }
}

// Whether `found` holds exactly the `expected` diagnostics, in any order
template <typename D>
[[nodiscard]] auto matches_all(gsl::span<const D> found, gsl::span<const D> expected) -> bool {
    if (found.size() != expected.size()) { return false; }
    // An expectation naming a place goes first, so one naming none can't take its diagnostic
    std::vector<const D*> wanted;
    for (const auto& e : expected) { wanted.emplace_back(&e); }
    std::ranges::stable_partition(wanted, [](const D* e) { return e->location().has_value(); });
    std::vector<bool> taken(found.size(), false);
    return std::ranges::all_of(wanted, [&](const D* e) {
        for (usize i{0}; i < found.size(); ++i) {
            if (!taken[i] && matches(found[i], *e)) {
                taken[i] = true;
                return true;
            }
        }
        return false;
    });
}

// Checks if the error list is matches the expected, dumping the list's contents otherwise.
template <typename E, std::convertible_to<E>... Es>
auto check_errors_against(gsl::span<const E> errors, Es&&... expected_errors) {
    const std::array expected_arr{std::forward<Es>(expected_errors)...};
    constexpr auto   expected_count{sizeof...(Es)};

    if constexpr (expected_count == 0) {
        check_errors<E>(errors);
    } else {
        if (errors.size() != expected_count) {
            for (const auto& e : errors) { fmt::println("{}", e); }
            CHECK(errors.size() == expected_count);
        }

        const auto ranges_eq{std::ranges::equal(errors, expected_arr, matches<E>)};
        if (!ranges_eq) { fmt::println("{}", errors); }
        CHECK(ranges_eq);
    }
}

template <typename DiagList, std::same_as<typename DiagList::value_type>... Es>
auto check_errors_against(const mod::module_t& module, Es&&... expected_errors) {
    const auto& diags{UNWRAP(module.diagnostics.as_opt<DiagList>())};
    check_errors_against<typename DiagList::value_type>(diags,
                                                        std::forward<Es>(expected_errors)...);
}

} // namespace ghoti::tests::helpers
