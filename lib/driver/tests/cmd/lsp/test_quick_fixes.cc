#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/code_actions.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view MAIN{"quick_fixes.gh"};
constexpr std::string_view OTHER{"quick_other.gh"};

// A program of one or two files, with what analyzing it reports and offers for the first
struct program {
    std::string main;
    std::string other{};

    [[nodiscard]] static auto uri_of(std::string_view name) -> std::string {
        return path_utils::path_to_uri(std::filesystem::weakly_canonical(name));
    }

    // The diagnostics of the first file and the quick fixes they carry
    [[nodiscard]] auto analyzed() const -> std::pair<lsp::json, lsp::json> {
        mod::overlay_loader loader;
        CHECK(loader.add(std::filesystem::path{MAIN}, main));
        if (!other.empty()) { CHECK(loader.add(std::filesystem::path{OTHER}, other)); }
        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(std::filesystem::path{MAIN}))};
        const auto lookup{
            [&](const std::filesystem::path& path) -> stdx::option<const source_file&> {
                const auto found{session->get_manager().find_loaded(path)};
                if (!found) { return stdx::none; }
                return found->source;
            }};
        auto diagnostics = lsp::to_lsp_diagnostics(*module, lookup);
        auto actions     = lsp::code_actions(uri_of(MAIN), diagnostics).value();
        return {std::move(diagnostics), std::move(actions)};
    }

    // Whether the first file still reports a diagnostic with `code`
    [[nodiscard]] auto reports(std::string_view code) const -> bool {
        const auto diagnostics = analyzed().first;
        return std::ranges::any_of(diagnostics,
                                   [&](lsp::json_view d) { return d.value("code", "") == code; });
    }

    // Whether a quick fix titled `title` is offered
    [[nodiscard]] auto offers(std::string_view title) const -> bool {
        const auto actions = analyzed().second;
        return std::ranges::any_of(
            actions, [&](lsp::json_view action) { return action.value("title", "") == title; });
    }

    // The program after the quick fix titled `title` is applied
    [[nodiscard]] auto fixed_by(std::string_view title) const -> program {
        const auto actions = analyzed().second;
        INFO(actions.dump());
        for (const auto action : actions) {
            if (action.value("title", "") != title) { continue; }
            program out{*this};
            for (const auto& [uri, edits] : action["edit"]["changes"].items()) {
                auto& text{uri == uri_of(MAIN) ? out.main : out.other};
                text = with_edits(text, edits);
            }
            return out;
        }
        FAIL("no quick fix is titled " << title);
        return *this;
    }

    // `text` with `edits` made, the last in the text first so the others' positions hold
    [[nodiscard]] static auto with_edits(const std::string& text, lsp::json_view edits)
        -> std::string {
        const source_file                                  source{text};
        std::vector<std::tuple<usize, usize, std::string>> spans;
        for (const auto edit : edits) {
            const auto at{[&](std::string_view end) {
                const auto position{edit["range"][end]};
                return source.offset_of(
                    {read<usize>(position["line"]), read<usize>(position["character"])});
            }};
            spans.emplace_back(at("start"), at("end"), read<std::string>(edit["newText"]));
        }
        std::ranges::sort(spans, std::greater{});
        auto out{text};
        for (const auto& [start, end, replacement] : spans) {
            out.replace(start, end - start, replacement);
        }
        return out;
    }
};

} // namespace

TEST_CASE("a misspelled name is fixed to the nearest one in scope") {
    const program local{"pub const f = fn(count: i32): i32 {\n    return coutn + 1;\n};\n"};
    REQUIRE(local.reports("UNDECLARED_IDENTIFIER"));
    const auto fixed{local.fixed_by("Change it to 'count'")};
    CHECK(fixed.main.contains("return count + 1;"));
    CHECK_FALSE(fixed.reports("UNDECLARED_IDENTIFIER"));

    // The note asks, since the fix is a guess
    const auto diagnostics = local.analyzed().first;
    CHECK(diagnostics.dump().contains("did you mean 'count'?"));

    // A name nothing is near has no fix
    const program far{"pub const f = fn(count: i32): i32 {\n    return zebra + count;\n};\n"};
    CHECK(far.analyzed().second.empty());
}

TEST_CASE("a misspelled field or module member is fixed to the nearest one it could be") {
    const program field{"const Box = struct { width: i32, height: i32 };\n"
                        "pub const f = fn(b: Box): i32 {\n"
                        "    return b.widht + b.height;\n"
                        "};\n"};
    REQUIRE(field.reports("UNDECLARED_IDENTIFIER"));
    const auto fixed{field.fixed_by("Change it to 'width'")};
    CHECK(fixed.main.contains("return b.width + b.height;"));
    CHECK_FALSE(fixed.reports("UNDECLARED_IDENTIFIER"));

    const program member{
        .main  = "import \"quick_other.gh\" as other;\npub const a = other.helpr + 1;\n",
        .other = "pub const helper = 1;\nconst helpers_private = 2;\n",
    };
    REQUIRE(member.reports("UNDECLARED_IDENTIFIER"));
    const auto renamed{member.fixed_by("Change it to 'helper'")};
    CHECK(renamed.main.contains("other.helper + 1"));
    CHECK_FALSE(renamed.reports("UNDECLARED_IDENTIFIER"));
}

TEST_CASE("a `let` that is written becomes a `let mut`, as the preferred fix") {
    const program written{"pub const f = fn(): i32 {\n"
                          "    let total = 1;\n"
                          "    total = 2;\n"
                          "    return total;\n"
                          "};\n"};
    REQUIRE(written.reports("ASSIGNMENT_TO_CONST"));
    const auto fixed{written.fixed_by("Make 'total' a 'let mut'")};
    CHECK(fixed.main.contains("let mut total = 1;"));
    CHECK_FALSE(fixed.reports("ASSIGNMENT_TO_CONST"));

    const auto actions = written.analyzed().second;
    CHECK(read<bool>(actions[0]["isPreferred"]));
}

TEST_CASE("an undeclared `std` is imported") {
    const program missing{"pub const eq = std.mem.eql;\n"};
    REQUIRE(missing.reports("UNDECLARED_IDENTIFIER"));
    const auto fixed{missing.fixed_by("Import std")};
    CHECK(fixed.main.starts_with("import std;\npub const eq"));
    CHECK_FALSE(fixed.reports("UNDECLARED_IDENTIFIER"));

    // After the imports the file already has
    const program second{.main  = "import \"quick_other.gh\" as other;\n"
                                  "pub const eq = std.mem.eql;\npub const o = other.one;\n",
                         .other = "pub const one = 1;\n"};
    CHECK(second.fixed_by("Import std")
              .main.starts_with("import \"quick_other.gh\" as other;\nimport std;\n"));
}

TEST_CASE("a match is given the arms it's missing") {
    const program partial{"const Color = enum { red, green, blue };\n"
                          "pub const f = fn(c: Color): i32 {\n"
                          "    return match (c) {\n"
                          "        .red => 1\n"
                          "    };\n"
                          "};\n"};
    REQUIRE(partial.reports("MISSING_FIELD"));
    const auto fixed{partial.fixed_by("Add the missing arms")};
    INFO(fixed.main);
    CHECK(fixed.main.contains("        .red => 1,\n"));
    CHECK(fixed.main.contains("        .green => unreachable,\n"));
    CHECK(fixed.main.contains("        .blue => unreachable,\n    };"));
    CHECK_FALSE(fixed.reports("MISSING_FIELD"));
}

TEST_CASE("an impl block is given the method its interface requires") {
    const program missing{"const Shape = interface {\n"
                          "    pub const area = fn(&self, scale: i32): i32;\n"
                          "};\n"
                          "const Box = struct { w: i32 };\n"
                          "impl Shape for Box {\n"
                          "}\n"};
    REQUIRE(missing.reports("MISSING_IMPL_METHOD"));
    const auto fixed{missing.fixed_by("Implement 'area'")};
    INFO(fixed.main);
    CHECK(fixed.main.contains("impl Shape for Box {\n"
                              "    pub const area = fn(&self, scale: i32): i32 {\n"
                              "        unreachable;\n"
                              "    };\n"
                              "}\n"));
    CHECK_FALSE(fixed.reports("MISSING_IMPL_METHOD"));
}

TEST_CASE("a private declaration or field of another file gets the level that reaches here") {
    const program hidden{
        .main  = "import \"quick_other.gh\" as other;\npub const a = other.secret + 1;\n",
        .other = "/// Kept to the file\nconst secret = 1;\n",
    };
    REQUIRE(hidden.reports("ILLEGAL_PRIVATE_ACCESS"));
    const auto fixed{hidden.fixed_by("Make 'secret' pub(package)")};
    CHECK(fixed.other == "/// Kept to the file\npub(package) const secret = 1;\n");
    CHECK(fixed.main == hidden.main);
    CHECK_FALSE(fixed.reports("ILLEGAL_PRIVATE_ACCESS"));

    const program field{
        .main  = "import \"quick_other.gh\" as other;\n"
                 "pub const f = fn(b: other.Box): i32 { return b.w; };\n",
        .other = "pub const Box = struct {\n    w: i32,\n};\n",
    };
    REQUIRE(field.reports("ILLEGAL_PRIVATE_ACCESS"));
    const auto shown{field.fixed_by("Make 'w' pub(package)")};
    CHECK(shown.other.contains("    pub(package) w: i32,\n"));
    CHECK_FALSE(shown.reports("ILLEGAL_PRIVATE_ACCESS"));
}

TEST_CASE("a private name taken over several lines gets its level where the statement starts") {
    const program hidden{
        .main  = "import \"quick_other.gh\" as other;\npub const a = other.L.MAX;\n",
        .other = "const Held = struct { pub const L = struct { pub const MAX = 1; }; };\n"
                 "const .{\n    // the one used\n    .|L|,\n} = Held;\n",
    };
    REQUIRE(hidden.reports("ILLEGAL_PRIVATE_ACCESS"));
    const auto fixed{hidden.fixed_by("Make 'L' pub(package)")};
    CHECK(fixed.other.contains(
        "\npub(package) const .{\n    // the one used\n    .|L|,\n} = Held;\n"));
    CHECK_FALSE(fixed.reports("ILLEGAL_PRIVATE_ACCESS"));
}

TEST_CASE("a private field in what a pattern takes apart gets its level on its own line") {
    const program hidden{
        .main  = "import \"quick_other.gh\" as other;\n"
                 "pub const f = fn(b: other.Box): i32 { return b.w; };\n",
        .other = "pub const .{ .|Box| } = struct {\n    pub const Box = struct {\n        w: i32,\n"
                 "    };\n};\n",
    };
    REQUIRE(hidden.reports("ILLEGAL_PRIVATE_ACCESS"));
    const auto fixed{hidden.fixed_by("Make 'w' pub(package)")};
    CHECK(fixed.other.contains("        pub(package) w: i32,\n"));
    CHECK_FALSE(fixed.reports("ILLEGAL_PRIVATE_ACCESS"));
}

TEST_CASE("a comparison a generic's bounds don't allow adds the bound that does") {
    const program bounded{"pub const less = fn(comptime T: type, a: T, b: T): bool where T: "
                          "builtin.PartialEquatable {\n"
                          "    return a < b;\n"
                          "};\n"
                          "pub const used = less(i32, 1, 2);\n"};
    REQUIRE(bounded.reports("BODY_EXCEEDS_BOUNDS"));
    const auto fixed{bounded.fixed_by("Bound it by 'builtin.PartialComparable' too")};
    CHECK(fixed.main.contains("where T: builtin.PartialEquatable + builtin.PartialComparable {"));
    CHECK_FALSE(fixed.reports("BODY_EXCEEDS_BOUNDS"));
}

TEST_CASE("a type an `impl I` parameter turns away derives `I` when it can") {
    const program missing{"const Named = interface {\n"
                          "    pub const name = fn(&self): []u8 { return \"x\"; };\n"
                          "};\n"
                          "const Thing = struct {};\n"
                          "const show = fn(v: impl Named): []u8 { return v.name(); };\n"
                          "pub const s = show(Thing{});\n"};
    REQUIRE(missing.reports("UNSATISFIED_BOUND"));
    const auto fixed{missing.fixed_by("Derive 'Named'")};
    CHECK(fixed.main.contains("@[derive(Named)] const Thing = struct {};\n"));
    CHECK_FALSE(fixed.reports("UNSATISFIED_BOUND"));

    // A written list takes it after the others
    const program listed{"const Named = interface {\n"
                         "    pub const name = fn(&self): []u8 { return \"x\"; };\n"
                         "};\n"
                         "@[derive(builtin.PartialEquatable)]\n"
                         "pub const Thing = struct {};\n"
                         "const show = fn(v: impl Named): []u8 { return v.name(); };\n"
                         "pub const s = show(Thing{});\n"};
    REQUIRE(listed.reports("UNSATISFIED_BOUND"));
    const auto added{listed.fixed_by("Derive 'Named'")};
    CHECK(added.main.contains("@[derive(builtin.PartialEquatable, Named)]\npub const Thing"));
    CHECK_FALSE(added.reports("UNSATISFIED_BOUND"));

    // A field that doesn't implement it would only move the error to the derive
    const program held{"const Named = interface {\n"
                       "    pub const name = fn(&self): []u8 { return \"x\"; };\n"
                       "};\n"
                       "const Thing = struct { v: i32 };\n"
                       "const show = fn(v: impl Named): []u8 { return v.name(); };\n"
                       "pub const s = show(Thing{ .v = 1 });\n"};
    REQUIRE(held.reports("UNSATISFIED_BOUND"));
    CHECK_FALSE(held.offers("Derive 'Named'"));

    // An interface with a method left to write can't be derived
    const program bodyless{"const Named = interface {\n"
                           "    pub const name = fn(&self): []u8;\n"
                           "};\n"
                           "const Thing = struct {};\n"
                           "const show = fn(v: impl Named): []u8 { return v.name(); };\n"
                           "pub const s = show(Thing{});\n"};
    REQUIRE(bodyless.reports("UNSATISFIED_BOUND"));
    CHECK_FALSE(bodyless.offers("Derive 'Named'"));
}

TEST_CASE("an unused result is discarded, or unwrapped when it can fail") {
    const program unused{"const one = fn(): i32 { return 1; };\n"
                         "pub const f = fn(): i32 {\n"
                         "    one();\n"
                         "    return 0;\n"
                         "};\n"};
    REQUIRE(unused.reports("UNUSED_RESULT"));
    const auto discarded{unused.fixed_by("Discard it with '_ ='")};
    CHECK(discarded.main.contains("    _ = one();\n"));
    CHECK_FALSE(discarded.reports("UNUSED_RESULT"));
    // A plain number can't fail, so there is nothing to unwrap
    CHECK(unused.analyzed().second.size() == 1);

    const program fallible{"import std;\n"
                           "const maybe = fn(): std.Option(i32) { return .of(1); };\n"
                           "pub const f = fn(): std.Option(i32) {\n"
                           "    maybe();\n"
                           "    return .of(0);\n"
                           "};\n"};
    REQUIRE(fallible.reports("UNUSED_RESULT"));
    CHECK(fallible.fixed_by("Pass its failure on with '?'").main.contains("    maybe()?;\n"));
    CHECK(fallible.fixed_by("Panic on its failure with '!'").main.contains("    maybe()!;\n"));
}

} // namespace ghoti::tests
