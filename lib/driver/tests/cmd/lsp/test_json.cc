#include <initializer_list>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto make_object() -> lsp::json { return {{"a", 1}}; }

// Each brace form nlohmann reads differently from what it looks like is rejected at compile time
template <typename T>
concept brace_copies = requires(const T& other, T&& temporary) {
    T{other};
    T{std::move(temporary)};
};
template <typename T>
concept braces_array_of_object = requires { T{{{"text", "x"}}}; };
template <typename T>
concept braces_array_of_members = requires { T{{{"a", 1}, {"b", 2}}}; };
template <typename T>
concept braces_object = requires { T{{"a", 1}}; } && requires { T{{"a", 1}, {"b", 2}}; };

static_assert(!brace_copies<lsp::json>);
static_assert(!braces_array_of_object<lsp::json>);
static_assert(!braces_array_of_members<lsp::json>);
static_assert(braces_object<lsp::json>);

// So is keeping a view into a temporary
template <typename T>
concept views_temporary = requires(T&& temporary) {
    { std::move(temporary).at("a") };
} || requires(T&& temporary) {
    { std::move(temporary)["a"] };
} || requires(T&& temporary) {
    { std::move(temporary).member("a") };
} || requires(T&& temporary) {
    { std::move(temporary).find("a") };
};

static_assert(!views_temporary<lsp::json>);
static_assert(views_temporary<lsp::json_view>);

} // namespace

TEST_CASE("json object literals nest, and arrays are written out") {
    const lsp::json value{
        {"params", {{"textDocument", {{"uri", "file:///a.gh"}}}}},
        {"changes", lsp::json::array({{{"text", "x"}}})},
        {"none", nullptr},
    };
    CHECK(value.at("params").at("textDocument").at("uri") == "file:///a.gh");
    REQUIRE(value.at("changes").is_array());
    CHECK(value.at("changes").size() == 1);
    CHECK(value.at("changes").at(0).at("text") == "x");
    CHECK(value.at("none").is_null());
    CHECK(value.dump() ==
          R"({"changes":[{"text":"x"}],"none":null,"params":{"textDocument":{"uri":"file:///a.gh"}}})");
}

TEST_CASE("json copies keep their value") {
    const auto original = make_object();
    auto       copy     = original;
    copy.set("b", 2);
    CHECK(original == lsp::json{{"a", 1}});
    CHECK(copy == lsp::json{{"a", 1}, {"b", 2}});

    const lsp::json from_view = original.at("a");
    CHECK(from_view == 1);
}

TEST_CASE("json lookups distinguish missing members") {
    const lsp::json value{{"name", "x"}, {"count", 3}, {"list", lsp::json::array({1, 2})}};
    CHECK_THROWS(value.at("absent"));
    CHECK(value.member("absent").is_null());
    CHECK(value["name"]["deeper"].is_null());
    CHECK(value["list"][1] == 2);
    CHECK(value["list"][5].is_null());
    CHECK_FALSE(value.find("absent"));
    CHECK(*value.find("count") == 3);
    CHECK(value.value("count", i64{0}) == 3);
    CHECK(value.value("absent", i64{7}) == 7);
    CHECK(value.value("name", "fallback") == "x");
    CHECK_THROWS(value.value("name", i64{0}));
}

TEST_CASE("json iterates arrays and objects as views") {
    const lsp::json value{{"x", 1}, {"y", 2}};
    i64             sum{0};
    for (const auto element : value) { sum += element.get<i64>(); }
    CHECK(sum == 3);

    std::string keys;
    for (const auto [key, element] : value.items()) { keys += key; }
    CHECK(keys == "xy");
}

TEST_CASE("json pointers read, write and erase nested values") {
    auto value = lsp::json::parse(R"({"params":{"changes":[{"text":"a"},{"text":"b"}]}})");
    REQUIRE(value);
    CHECK(value->at_pointer("/params/changes/1/text") == lsp::json{"b"});
    CHECK_FALSE(value->at_pointer("/params/missing"));

    value->set_at("/params/changes/0/text", "c");
    CHECK(value->at("params").at("changes").at(0).at("text") == "c");

    value->erase_at("/params/changes/0");
    CHECK(value->at("params").at("changes").size() == 1);
    CHECK(value->at("params").at("changes").at(0).at("text") == "b");
}

TEST_CASE("json parsing rejects what isn't JSON") {
    CHECK_FALSE(lsp::json::parse("{"));
    CHECK(lsp::json::parse("[]").value().is_array());
}

} // namespace ghoti::tests
