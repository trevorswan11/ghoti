#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "support/string_utils.hh"

namespace ghoti::tests {

TEST_CASE("Lowercase string comptime construction") {
    STATIC_CHECK(string_utils::lowercase_str<>("a").view() == "a");
    STATIC_CHECK(string_utils::lowercase_str<>("A").view() == "a");
    STATIC_CHECK(string_utils::lowercase_str<>("").view().empty());
    STATIC_CHECK(string_utils::lowercase_str<>("asdfA_ffa").view() == "asdfa_ffa");
}

TEST_CASE("Splitting a string on a delimiter") {
    using pieces = std::vector<std::string_view>;
    CHECK(string_utils::split("", ", ").empty());
    CHECK(string_utils::split("a", ", ") == pieces{"a"});
    CHECK(string_utils::split("a, b, c", ", ") == pieces{"a", "b", "c"});
    CHECK(string_utils::split("a, b, ", ", ") == pieces{"a", "b"});
    CHECK(string_utils::split("a, , b", ", ") == pieces{"a", "", "b"});
}

TEST_CASE("fuzzy_score matches a query's characters in order, ignoring case") {
    CHECK(string_utils::fuzzy_score("ArrayList", "arli"));
    CHECK(string_utils::fuzzy_score("ArrayList", ""));
    CHECK_FALSE(string_utils::fuzzy_score("ArrayList", "lia"));
    CHECK_FALSE(string_utils::fuzzy_score("map", "maps"));
}

TEST_CASE("fuzzy_score ranks exact names, then word starts and runs, then shorter names") {
    const auto score{[](std::string_view name, std::string_view query) {
        return string_utils::fuzzy_score(name, query).value_or(-1'000);
    }};
    CHECK(score("map", "map") > score("map_keys", "map"));
    CHECK(score("put_back", "pb") > score("plumb", "pb"));
    CHECK(score("ArrayList", "al") > score("Arsenal", "al"));
    CHECK(score("alloc", "all") > score("a_long_list", "all"));
}

} // namespace ghoti::tests
