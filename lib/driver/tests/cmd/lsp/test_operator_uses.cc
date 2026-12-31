#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "driver/cmd/lsp/json.hh"
#include "helpers/lsp_session.hh"

// Requests at an operator that calls a type's impl
namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("operator_uses.gh")};

constexpr std::string_view SOURCE{
    "const S = struct { a: i32 };\n"
    "impl builtin.Add(S) for S {\n"
    "    /// Adds the two.\n"
    "    pub const ${given}add = fn(&self, rhs: &S): S { return .{ .a = self.a + rhs.a }; };\n"
    "}\n"
    "impl builtin.Neg for S {\n"
    "    pub const ${neg}neg = fn(&self): S { return .{ .a = -self.a }; };\n"
    "}\n"
    "pub const main = fn(): i32 {\n"
    "    let s: S = .{ .a = 1 };\n"
    "    let t = (s) // +\n"
    "        ${plus}+ s;\n"
    "    let u = ${minus}-t;\n"
    "    let mut w = t;\n"
    "    w ${assigned}+= u;\n"
    "    return u.a ${plain}+ s.${named}add(&t).a + w.a;\n"
    "};\n"};

} // namespace

TEST_CASE("An operator leads to the method it calls, and is one of its uses") {
    lsp_session session;
    session.open(URI, SOURCE);
    REQUIRE(session.diagnostics(URI).empty());

    const auto definition{[&](std::string_view marker) {
        const auto found = session.request("textDocument/definition", session.at(URI, marker));
        return found["result"].dump();
    }};
    CHECK(definition("plus").contains(session.position("given").dump()));
    CHECK(definition("assigned").contains(session.position("given").dump()));
    CHECK(definition("minus").contains(session.position("neg").dump()));
    CHECK(definition("plain") == "null");

    const auto hover = session.request("textDocument/hover", session.at(URI, "plus"));
    CHECK(hover["result"].dump().contains("Adds the two."));

    // An operator is a use of the method, whose name is `builtin`'s to change
    const auto uses =
        session.request("textDocument/references",
                        session.at(URI, "given", {{"context", {{"includeDeclaration", false}}}}));
    for (const auto marker : {"plus", "assigned", "named"}) {
        CAPTURE(marker);
        CHECK(uses["result"].dump().contains(session.position(marker).dump()));
    }
    const auto edits =
        session.request("textDocument/rename", session.at(URI, "named", {{"newName", "sum"}}));
    CHECK(edits.contains("error"));
}

} // namespace ghoti::tests
