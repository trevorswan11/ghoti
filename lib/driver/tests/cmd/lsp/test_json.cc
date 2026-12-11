#include <initializer_list>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"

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
    { std::move(temporary).at_opt("a") };
} || requires(T&& temporary) {
    { std::move(temporary).at_opt(0) };
} || requires(T&& temporary) {
    { std::move(temporary).at_pointer_opt("/a") };
} || requires(T&& temporary) {
    { std::move(temporary)["a"] };
} || requires(T&& temporary) {
    { std::move(temporary).member("a") };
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
    CHECK(value["params"]["textDocument"]["uri"] == "file:///a.gh");
    REQUIRE(value["changes"].is_array());
    CHECK(value["changes"].size() == 1);
    CHECK(value["changes"][0]["text"] == "x");
    CHECK(value["none"].is_null());
    CHECK(
        value.dump() ==
        R"({"changes":[{"text":"x"}],"none":null,"params":{"textDocument":{"uri":"file:///a.gh"}}})");
}

TEST_CASE("json copies keep their value") {
    const auto original = make_object();
    auto       copy     = original;
    copy.set("b", 2);
    CHECK(original == lsp::json{{"a", 1}});
    CHECK(copy == lsp::json{{"a", 1}, {"b", 2}});

    const lsp::json from_view = original["a"];
    CHECK(from_view == 1);
}

TEST_CASE("json lookups distinguish missing members") {
    const lsp::json value{{"name", "x"}, {"count", 3}, {"list", lsp::json::array({1, 2})}};
    CHECK_FALSE(value.at_opt("absent"));
    CHECK(*value.at_opt("count") == 3);
    CHECK(value.member("absent").is_null());
    CHECK(value["name"]["deeper"].is_null());
    CHECK(value["list"][1] == 2);
    CHECK(*value["list"].at_opt(1) == 2);
    CHECK_FALSE(value["list"].at_opt(5));
    CHECK(value["list"][5].is_null());
    CHECK(value.value("count", i64{0}) == 3);
    CHECK(value.value("absent", i64{7}) == 7);
    CHECK(value.value("name", "fallback") == "x");
    CHECK(value.value("name", i64{4}) == 4);
}

TEST_CASE("json reads a value only as a type it holds") {
    const lsp::json value{
        {"name", "x"},
        {"negative", -1},
        {"big", 300},
        {"fraction", 1.5},
        {"flag", true},
    };
    CHECK(value["name"].get_as_opt<std::string>().value_or("") == "x");
    CHECK_FALSE(value["name"].get_as_opt<i64>());
    CHECK(value["negative"].get_as_opt<i64>().value_or(0) == -1);
    CHECK_FALSE(value["negative"].get_as_opt<usize>());
    CHECK_FALSE(value["big"].get_as_opt<u8>());
    CHECK(value["big"].get_as_opt<u16>().value_or(0) == 300);
    CHECK_FALSE(value["fraction"].get_as_opt<i64>());
    CHECK(value["fraction"].get_as_opt<f64>().value_or(0) == 1.5);
    CHECK(value["big"].get_as_opt<f64>().value_or(0) == 300.0);
    CHECK(value["flag"].get_as_opt<bool>().value_or(false));
    CHECK_FALSE(value["flag"].get_as_opt<i64>());
    CHECK_FALSE(value["absent"].get_as_opt<std::string>());
}

TEST_CASE("json iterates arrays and objects as views") {
    const lsp::json value{{"x", 1}, {"y", 2}};
    i64             sum{0};
    for (const auto element : value) { sum += read<i64>(element); }
    CHECK(sum == 3);

    std::string keys;
    for (const auto [key, element] : value.items()) { keys += key; }
    CHECK(keys == "xy");
}

TEST_CASE("json pointers read, write and erase nested values") {
    auto value = lsp::json::parse(R"({"params":{"changes":[{"text":"a"},{"text":"b"}]}})");
    REQUIRE(value);
    CHECK(*value->at_pointer_opt("/params/changes/1/text") == "b");
    CHECK_FALSE(value->at_pointer_opt("/params/missing"));
    CHECK_FALSE(value->at_pointer_opt("/params/changes/x"));
    CHECK_FALSE(value->at_pointer_opt("/params/changes/01"));
    CHECK_FALSE(value->at_pointer_opt("params"));
    CHECK_FALSE(value->at_pointer_opt("/params/~2"));
    CHECK(*value->at_pointer_opt("") == *value);

    CHECK(value->set_at("/params/changes/0/text", "c"));
    CHECK((*value)["params"]["changes"][0]["text"] == "c");
    CHECK(value->set_at("/params/changes/-", lsp::json{{"text", "d"}}));
    CHECK((*value)["params"]["changes"][2]["text"] == "d");
    CHECK(value->set_at("/made/up", 1));
    CHECK((*value)["made"]["up"] == 1);

    // A pointer through a string, past an array's end or malformed changes nothing
    const auto before = *value;
    CHECK_FALSE(value->set_at("/params/changes/0/text/deeper", 1));
    CHECK_FALSE(value->set_at("/params/changes/9", 1));
    CHECK_FALSE(value->set_at("params", 1));
    CHECK(*value == before);

    CHECK(value->erase_at("/params/changes/0"));
    CHECK((*value)["params"]["changes"].size() == 2);
    CHECK((*value)["params"]["changes"][0]["text"] == "b");
    CHECK_FALSE(value->erase_at("/params/changes/5"));
    CHECK_FALSE(value->erase_at("/params/absent"));
}

TEST_CASE("json pointer tokens unescape '~0' and '~1'") {
    const lsp::json value{{"a/b", 1}, {"c~d", 2}};
    CHECK(*value.at_pointer_opt("/a~1b") == 1);
    CHECK(*value.at_pointer_opt("/c~0d") == 2);
}

TEST_CASE("json parsing rejects what isn't JSON") {
    CHECK_FALSE(lsp::json::parse("{"));
    CHECK(lsp::json::parse("[]").value().is_array());
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("A top-level parse keeps an object's own members and leaves nested containers out") {
    const auto head = lsp::json::parse_top_level(
        R"({"id": 3, "method": "x", "result": {"deep": [1, 2, {"deeper": true}]}, "list": [1]})");
    REQUIRE(head);
    CHECK(head->member("id") == 3);
    CHECK(head->member("method") == "x");
    CHECK_FALSE(head->member("result").contains("deep"));
    CHECK_FALSE(head->member("list").is_array());
    const auto listed = lsp::json::parse_top_level(R"({"result": [1, 2, [3]], "id": 1})");
    REQUIRE(listed);
    CHECK(listed->member("id") == 1);
    CHECK_FALSE(listed->member("result").is_array());
    CHECK_FALSE(lsp::json::parse_top_level("{not json"));
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("A client head keeps the method, the id and the document a message is about") {
    const auto head = lsp::json::parse_client_head(
        R"({"jsonrpc": "2.0", "id": 4, "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": "file:///a.gh", "version": 3, "text": "big"},
                       "contentChanges": [{"text": "big"}]}})");
    REQUIRE(head);
    CHECK(head->member("id") == 4);
    CHECK(head->member("method") == "textDocument/didChange");
    const auto doc{head->member("params").member("textDocument")};
    CHECK(doc.member("uri") == "file:///a.gh");
    CHECK(doc.member("version") == 3);
    CHECK_FALSE(doc.contains("text"));
    CHECK_FALSE(head->member("params").contains("contentChanges"));
}

} // namespace ghoti::tests
