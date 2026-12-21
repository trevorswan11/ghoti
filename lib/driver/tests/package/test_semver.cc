#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "driver/package/semver.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A version is three numbers and an optional pre-release") {
    const auto v{UNWRAP(package::version::parse("1.4.10-alpha.2+build5"))};
    CHECK(v.major == 1);
    CHECK(v.minor == 4);
    CHECK(v.patch == 10);
    CHECK(v.pre == "alpha.2");
    CHECK(v.to_string() == "1.4.10-alpha.2");

    const std::string_view bad{GENERATE(
        "", "1", "1.2", "1.2.3.4", "01.2.3", "1.2.x", "v1.2.3", "1.2.3-", "1.2.3-a..b", "-1.2.3")};
    CAPTURE(bad);
    CHECK_FALSE(package::version::parse(bad));
}

TEST_CASE("Versions order by number, a pre-release before its release") {
    const auto v{[](std::string_view text) { return UNWRAP(package::version::parse(text)); }};
    CHECK(v("1.2.3") < v("1.2.4"));
    CHECK(v("1.9.0") < v("1.10.0"));
    CHECK(v("1.0.0-alpha") < v("1.0.0"));
    CHECK(v("1.0.0-alpha") < v("1.0.0-alpha.1"));
    CHECK(v("1.0.0-alpha.2") < v("1.0.0-alpha.10"));
    CHECK(v("1.0.0-alpha.9") < v("1.0.0-beta"));
    CHECK(v("1.0.0-1") < v("1.0.0-alpha"));
    CHECK(v("2.0.0") == v("2.0.0+other"));
}

TEST_CASE("A requirement accepts the versions its operators allow") {
    struct row {
        std::string_view needs;
        std::string_view version;
        bool             accepted;
    };
    const auto each{GENERATE(row{"^1.3", "1.3.0", true},
                             row{"^1.3", "1.9.4", true},
                             row{"^1.3", "2.0.0", false},
                             row{"^1.3", "1.2.9", false},
                             row{"1.3", "1.4.0", true},
                             row{"^0.3.1", "0.3.9", true},
                             row{"^0.3.1", "0.4.0", false},
                             row{"^0.0.3", "0.0.3", true},
                             row{"^0.0.3", "0.0.4", false},
                             row{"^0", "0.9.0", true},
                             row{"^0.0", "0.0.9", true},
                             row{"^0.0", "0.1.0", false},
                             row{"~1.3.2", "1.3.9", true},
                             row{"~1.3.2", "1.4.0", false},
                             row{"~1", "1.9.0", true},
                             row{"=1.4.0", "1.4.0", true},
                             row{"=1.4.0", "1.4.1", false},
                             row{"=1.4", "1.4.7", true},
                             row{"=1.4", "1.5.0", false},
                             row{">=0.4.0", "0.4.0", true},
                             row{">=0.4.0", "0.3.9", false},
                             row{">1.3", "1.3.9", false},
                             row{">1.3", "1.4.0", true},
                             row{">1.3.0", "1.3.1", true},
                             row{"<2", "1.99.0", true},
                             row{"<2", "2.0.0", false},
                             row{"<=1.3", "1.3.9", true},
                             row{"<=1.3", "1.4.0", false},
                             row{">=1.0, <2.0", "1.5.0", true},
                             row{">=1.0, <2.0", "2.0.0", false},
                             row{">=1.0.0", "1.0.0-rc.1", false})};
    CAPTURE(each.needs, each.version);
    const auto needs{UNWRAP(package::requirement::parse(each.needs))};
    CHECK(needs.matches(UNWRAP(package::version::parse(each.version))) == each.accepted);
}

TEST_CASE("A requirement nothing can read is refused") {
    const std::string_view bad{GENERATE("", ">=", "^x", "1.2.3.4", ">=1.0,", "=>1.0", "^1.2-rc")};
    CAPTURE(bad);
    CHECK_FALSE(package::requirement::parse(bad));
}

} // namespace ghoti::tests
