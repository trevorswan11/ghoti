#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "driver/cmd/lsp/json.hh"
#include "helpers/lsp_session.hh"

// Requests about a method whose name a type's interface gives another method (#1558)
namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("shared_method_names.gh")};

// The type's own `f` in its body, called three times, and the interface's, called twice
constexpr std::string_view IN_BODY{
    "const I = interface { pub const ${iface}f = fn(&self, k: i32): i32; };\n"
    "const A = struct { a: i32, pub const ${own}f = fn(&self): i32 { return self.a; }; };\n"
    "impl I for A { pub const ${given}f = fn(&self, k: i32): i32 {\n"
    "    return self.${inside}f() + k;\n"
    "}; }\n"
    "const g = fn(x: &impl I): i32 { return x.${bounded}f(${bounded_arg}1); };\n"
    "pub const main = fn(): i32 {\n"
    "    let a = A{ .a = 1 };\n"
    "    return a.${plain}f(${plain_arg}) + A.${path}f(&a) + I.${named}f(&a, 2) + g(&a);\n"
    "};\n"};

// The same, with the type's own in an inherent impl after the interface's
constexpr std::string_view INHERENT{
    "const I = interface { pub const ${iface}f = fn(&self, k: i32): i32; };\n"
    "const A = struct { a: i32 };\n"
    "impl I for A { pub const ${given}f = fn(&self, k: i32): i32 {\n"
    "    return self.${inside}f() + k;\n"
    "}; }\n"
    "impl A { pub const ${own}f = fn(&self): i32 { return self.a; }; }\n"
    "const g = fn(x: &impl I): i32 { return x.${bounded}f(${bounded_arg}1); };\n"
    "pub const main = fn(): i32 {\n"
    "    let a = A{ .a = 1 };\n"
    "    return a.${plain}f(${plain_arg}) + A.${path}f(&a) + I.${named}f(&a, 2) + g(&a);\n"
    "};\n"};

// Where the ranges `found` holds start, in order
[[nodiscard]] auto starts_of(const lsp::json& found) -> std::vector<std::string> {
    std::vector<std::string> starts;
    for (const auto& each : found) { starts.emplace_back(each["range"]["start"].dump()); }
    std::ranges::sort(starts);
    return starts;
}

[[nodiscard]] auto positions(const lsp_session&                   session,
                             const std::vector<std::string_view>& markers)
    -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(markers.size());
    for (const auto marker : markers) { out.emplace_back(session.position(marker).dump()); }
    std::ranges::sort(out);
    return out;
}

const std::vector<std::string_view> OWN{"own", "inside", "plain", "path"};
const std::vector<std::string_view> GIVEN{"iface", "given", "bounded", "named"};

} // namespace

TEST_CASE("Navigation and rename keep a type's own method apart from its interface's") {
    const auto  source{GENERATE(IN_BODY, INHERENT)};
    lsp_session session;
    session.open(URI, source);
    REQUIRE(session.diagnostics(URI).empty());

    for (const auto marker : {"inside", "plain", "path"}) {
        CAPTURE(marker);
        const auto found = session.request("textDocument/definition", session.at(URI, marker));
        CHECK(found["result"]["range"]["start"] == session.position("own"));
        const auto hover = session.request("textDocument/hover", session.at(URI, marker));
        CHECK(hover["result"].dump().contains("fn(self: &A): i32"));
    }
    for (const auto marker : {"bounded", "named"}) {
        CAPTURE(marker);
        const auto found = session.request("textDocument/definition", session.at(URI, marker));
        CHECK(found["result"]["range"]["start"] != session.position("own"));
        const auto hover = session.request("textDocument/hover", session.at(URI, marker));
        CHECK(hover["result"].dump().contains("i32): i32"));
    }

    const auto references{[&](std::string_view marker) {
        const auto found =
            session.request("textDocument/references",
                            session.at(URI, marker, {{"context", {{"includeDeclaration", true}}}}));
        return starts_of(found["result"]);
    }};
    CHECK(references("plain") == positions(session, OWN));
    CHECK(references("given") == positions(session, GIVEN));

    const auto renamed{[&](std::string_view marker) {
        const auto edits =
            session.request("textDocument/rename", session.at(URI, marker, {{"newName", "h"}}));
        return starts_of(edits["result"]["changes"][URI]);
    }};
    CHECK(renamed("own") == positions(session, OWN));
    CHECK(renamed("iface") == positions(session, GIVEN));
}

TEST_CASE("Completion and signature help show the method a call would reach") {
    const auto  source{GENERATE(IN_BODY, INHERENT)};
    lsp_session session;
    session.open(URI, source);

    const auto detail_at{[&](std::string_view marker) {
        const auto listed = session.request("textDocument/completion", session.at(URI, marker));
        std::vector<std::string> details;
        for (const auto& item : listed["result"]["items"]) {
            if (item.value("label", "") == "f") { details.emplace_back(item.value("detail", "")); }
        }
        return details;
    }};
    CHECK(detail_at("plain") == std::vector<std::string>{"fn(&self): i32"});
    CHECK(detail_at("path") == std::vector<std::string>{"fn(&self): i32"});
    CHECK(detail_at("bounded") == std::vector<std::string>{"fn(&self, k: i32): i32"});

    const auto help_at{[&](std::string_view marker) {
        const auto help = session.request("textDocument/signatureHelp", session.at(URI, marker));
        return help["result"].dump();
    }};
    CHECK(help_at("plain_arg").contains("f(): i32"));
    CHECK(help_at("bounded_arg").contains("i32): i32"));
}

} // namespace ghoti::tests
