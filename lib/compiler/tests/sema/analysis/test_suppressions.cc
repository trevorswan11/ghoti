#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/suppressions.hh"
#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The names an unused-name warning is reported for in `source`
[[nodiscard]] auto unused_in(std::string_view         source,
                             sema::deprecation_policy policy = sema::deprecation_policy::WARN)
    -> std::vector<std::string> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    const auto               found{helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.testing = true, .unused_policy = policy})};
    std::vector<std::string> names;
    for (const auto* list : {&found.warnings, &found.errors}) {
        for (const auto& d : *list) {
            if (d.get_error() != sema::error::UNUSED_DECLARATION) { continue; }
            const auto message{d.get_message().value_or("")};
            const auto open{message.find('\'')};
            names.emplace_back(message.substr(open + 1, message.find('\'', open + 1) - open - 1));
        }
    }
    std::ranges::sort(names);
    return names;
}

} // namespace

TEST_CASE("NOLINT comments name the lines and warnings they leave out") {
    const auto nolint{sema::suppressions::of(R"(const a = 1; // NOLINT(unused)
// NOLINTNEXTLINE(deprecated, unused)
const b = 2;
const c = 3; // NOLINT
// NOLINTBEGIN(unused)
const d = 4;
const e = 5;
// NOLINTEND(unused)
const f = 6; // NOLINTED is not one
)")};
    using sema::error;
    CHECK(nolint.suppresses(0, error::UNUSED_DECLARATION));
    CHECK_FALSE(nolint.suppresses(0, error::DEPRECATED_USE));
    CHECK(nolint.suppresses(2, error::UNUSED_DECLARATION));
    CHECK(nolint.suppresses(2, error::DEPRECATED_USE));
    CHECK(nolint.suppresses(3, error::ALIASED_MUTABLE_CAPTURE));
    CHECK(nolint.suppresses(5, error::UNUSED_DECLARATION));
    CHECK(nolint.suppresses(6, error::UNUSED_DECLARATION));
    CHECK_FALSE(nolint.suppresses(8, error::UNUSED_DECLARATION));
    // An error that isn't a warning family is never left out
    CHECK_FALSE(nolint.suppresses(3, error::TYPE_MISMATCH));
    CHECK(sema::suppressions::of("const x = 1;\n").empty());
}

TEST_CASE("NOLINT leaves out unused-name warnings, even under --unused=error") {
    constexpr std::string_view source{R"(
const kept = 1; // NOLINT(unused)
// NOLINTNEXTLINE(unused)
const above = 2;
const reported = 3;
const other = 4; // NOLINT(deprecated)
// NOLINTBEGIN(unused)
const first = 5;
const second = 6;
// NOLINTEND(unused)
)"};
    CHECK(unused_in(source) == std::vector<std::string>{"other", "reported"});
    CHECK(unused_in(source, sema::deprecation_policy::DENY) ==
          std::vector<std::string>{"other", "reported"});
}

} // namespace ghoti::tests
