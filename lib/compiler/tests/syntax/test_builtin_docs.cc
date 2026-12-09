#include <algorithm>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "compiler/syntax/builtins.hh"

namespace ghoti::tests {

TEST_CASE("every builtin and special form has a signature and documentation") {
    const auto described{[](std::string_view name) {
        const auto doc{syntax::builtin_doc_of(name)};
        return doc && doc->signature.starts_with(name) && !doc->doc.empty() &&
               !doc->section.empty();
    }};

    for (const auto& builtin : syntax::ALL_BUILTINS) {
        INFO(builtin.name);
        CHECK(described(builtin.name));
    }
    for (const auto& form : syntax::builtins::SPECIAL_FORMS) {
        INFO(form.name);
        CHECK(described(form.name));
    }

    CHECK(syntax::all_builtin_docs().size() ==
          syntax::ALL_BUILTINS.size() + syntax::builtins::SPECIAL_FORMS.size());
    CHECK_FALSE(syntax::builtin_doc_of("@notABuiltin"));
}

TEST_CASE("a builtin's documentation keeps no link to the docs site") {
    for (const auto& doc : syntax::all_builtin_docs()) {
        INFO(doc.name);
        CHECK_FALSE(doc.doc.contains("]("));
    }

    const auto type_of{syntax::builtin_doc_of("@TypeOf")};
    REQUIRE(type_of);
    CHECK(type_of->doc.contains("their peer type:"));
    CHECK(type_of->section == "Introspection & Metadata");
}

} // namespace ghoti::tests
