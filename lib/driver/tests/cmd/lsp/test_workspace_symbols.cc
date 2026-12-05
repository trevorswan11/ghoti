#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "driver/cmd/lsp/workspace_symbols.hh"

namespace ghoti::tests {

TEST_CASE("fuzzy_score matches a query's characters in order, ignoring case") {
    CHECK(lsp::fuzzy_score("ArrayList", "arli"));
    CHECK(lsp::fuzzy_score("ArrayList", ""));
    CHECK_FALSE(lsp::fuzzy_score("ArrayList", "lia"));
    CHECK_FALSE(lsp::fuzzy_score("map", "maps"));
}

TEST_CASE("fuzzy_score ranks exact names, then word starts and runs, then shorter names") {
    const auto score{[](std::string_view name, std::string_view query) {
        return lsp::fuzzy_score(name, query).value_or(-1'000);
    }};
    CHECK(score("map", "map") > score("map_keys", "map"));
    CHECK(score("put_back", "pb") > score("plumb", "pb"));
    CHECK(score("ArrayList", "al") > score("Arsenal", "al"));
    CHECK(score("alloc", "all") > score("a_long_list", "all"));
}

} // namespace ghoti::tests
