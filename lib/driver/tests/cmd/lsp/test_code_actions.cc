#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/code_actions.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view URI{"file:///code_actions.gh"};

// The quick fixes offered for every diagnostic analyzing `source` reports
[[nodiscard]] auto actions_for(std::string_view source) -> lsp::json {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"code_actions.gh"};
    CHECK(loader.add(path, std::string{source}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    return lsp::code_actions(std::string{URI}, diagnostics).value();
}

// The one edit an action makes
[[nodiscard]] auto edit_of(lsp::json_view action) -> lsp::json {
    return lsp::json{action["edit"]["changes"][URI][0]};
}

[[nodiscard]] auto titled(lsp::json_view actions, std::string_view title) -> lsp::json {
    for (const auto action : actions) {
        if (action["title"] == title) { return lsp::json{action}; }
    }
    FAIL("no action titled " << title);
    return {};
}

} // namespace

TEST_CASE("a missing token is inserted right after the token before it, as the preferred fix") {
    const auto actions = actions_for("pub const a = 1\npub const b = 2;\n");
    INFO(actions.dump());
    const auto insert = titled(actions, "Insert missing ';'");
    CHECK(read<bool>(insert["isPreferred"]));
    CHECK(read<std::string>(insert["kind"]) == "quickfix");
    const auto edit = edit_of(insert);
    CHECK(edit["newText"] == ";");
    CHECK(read<i64>(edit["range"]["start"]["line"]) == 0);
    CHECK(read<i64>(edit["range"]["start"]["character"]) == 15);
}

TEST_CASE("a declaration without a binding keyword offers each one") {
    const auto actions = actions_for("pub X = 5;\n");
    INFO(actions.dump());
    for (const std::string_view keyword : {"const", "let", "let mut"}) {
        const auto add = titled(actions, std::string{"Add '"} + std::string{keyword} + "'");
        CHECK_FALSE(read<bool>(add["isPreferred"]));
        const auto edit = edit_of(add);
        CHECK(edit["newText"] == std::string{keyword} + " ");
    }
}

TEST_CASE("a stale copy can be shared or kept through the closure's capture clause") {
    constexpr std::string_view made{"    let get = fn(): i32 { return n; };"};
    const auto actions = actions_for(std::string{"pub const f = fn(): i32 {\n"
                                                 "    let mut n: i32 = 1;\n"} +
                                     std::string{made} + "\n    n = 5;\n    return get();\n};\n");
    INFO(actions.dump());
    const auto body{static_cast<i64>(made.find('{'))};
    const auto share = edit_of(titled(actions, "Share 'n' with '&n'"));
    CHECK(share["newText"] == "|&n| ");
    CHECK(read<i64>(share["range"]["start"]["character"]) == body);
    const auto keep = edit_of(titled(actions, "Keep the copy of 'n' with 'n'"));
    CHECK(keep["newText"] == "|n| ");
}

TEST_CASE("a borrow that escapes becomes a copy") {
    constexpr std::string_view returned{"    return fn(): i32 |&n| { return n; };"};
    const auto                 actions = actions_for(std::string{"pub const f = fn(): auto {\n"
                                                                 "    let mut n: i32 = 1;\n"} +
                                                     std::string{returned} + "\n};\n");
    INFO(actions.dump());
    const auto entry{static_cast<i64>(returned.find("&n"))};
    const auto copy = edit_of(titled(actions, "Copy 'n' into the closure"));
    CHECK(copy["newText"] == "n");
    CHECK(read<i64>(copy["range"]["start"]["character"]) == entry);
    CHECK(read<i64>(copy["range"]["end"]["character"]) == entry + 2);
}

TEST_CASE("one fix copies every borrow that escapes, and keeps the writes of those written") {
    constexpr std::string_view returned{"    return fn(): i32 { n += 1; return n + k; };"};
    const auto                 prefix{std::string{"pub const f = fn(): auto {\n"
                                                  "    let mut n: i32 = 1;\n"
                                                  "    let mut k: i32 = 1;\n"}};
    const auto                 written = actions_for(prefix + std::string{returned} + "\n};\n");
    INFO(written.dump());
    const auto own = edit_of(titled(written, "Copy 'n' into the closure"));
    CHECK(own["newText"] == "|mut n| ");
    CHECK(read<i64>(own["range"]["start"]["character"]) == static_cast<i64>(returned.find('{')));

    const auto both =
        actions_for(prefix + "    return fn(): i32 { n += 1; k += 1; return n + k; };\n};\n");
    INFO(both.dump());
    const auto all = edit_of(titled(both, "Copy 'n', 'k' into the closure"));
    CHECK(all["newText"] == "|mut n, mut k| ");
}

TEST_CASE("the copy fix edits the closure that escapes, not one inside it") {
    constexpr std::string_view made{"    let g = fn(): i32 {"};
    const auto                 actions = actions_for(std::string{"pub const f = fn(): auto {\n"
                                                                 "    let mut n: i32 = 1;\n"} +
                                                     std::string{made} +
                                                     "\n        let h = fn(): void { n += 1; };\n"
                                                     "        h();\n"
                                                     "        return n;\n"
                                                     "    };\n"
                                                     "    return g;\n};\n");
    INFO(actions.dump());
    const auto copy = edit_of(titled(actions, "Copy 'n' into the closure"));
    CHECK(copy["newText"] == "|mut n| ");
    CHECK(read<i64>(copy["range"]["start"]["line"]) == 2);
    CHECK(read<i64>(copy["range"]["start"]["character"]) == static_cast<i64>(made.find('{')));
}

TEST_CASE("a diagnostic without fixes offers nothing, and a malformed fix is refused") {
    const auto none = lsp::json::array({lsp::json{{"code", "TYPE_MISMATCH"}, {"message", "x"}}});
    CHECK(lsp::code_actions(std::string{URI}, none).value().empty());

    const auto broken = lsp::json::array(
        {lsp::json{{"data", {{"fixes", lsp::json::array({lsp::json{{"title", 3}}})}}}}});
    CHECK_FALSE(lsp::code_actions(std::string{URI}, broken).has_value());
}

TEST_CASE("a future written where its output is wanted offers the missing `.await`") {
    constexpr std::string_view made{"    let x: i32 = answer();"};
    const auto actions = actions_for(std::string{"const answer = async fn(): i32 { return 42; };\n"
                                                 "pub const use = async fn(): i32 {\n"} +
                                     std::string{made} +
                                     "\n    return x;\n};\n"
                                     "pub const main = fn(): void { _ = use(); };\n");
    INFO(actions.dump());
    const auto edit = edit_of(titled(actions, "Add `.await` to wait for its output"));
    CHECK(edit["newText"] == ".await");
    CHECK(read<i64>(edit["range"]["start"]["line"]) == 2);
    CHECK(read<i64>(edit["range"]["start"]["character"]) == static_cast<i64>(made.size() - 1));
}

TEST_CASE("a plain `for` over a stream offers the missing `.await`") {
    constexpr std::string_view loop{"    for (items(3)) |v| { total += v; }"};
    const auto                 actions =
        actions_for(std::string{"const items = async gen fn(n: i32): i32 { yield n; };\n"
                                "pub const use = async fn(): i32 {\n"
                                "    let mut total: i32 = 0;\n"} +
                    std::string{loop} +
                    "\n    return total;\n};\n"
                    "pub const main = fn(): void { _ = use(); };\n");
    INFO(actions.dump());
    const auto edit = edit_of(titled(actions, "Add `.await` to take each item as it comes"));
    CHECK(edit["newText"] == ".await ");
    CHECK(read<i64>(edit["range"]["start"]["line"]) == 3);
    CHECK(read<i64>(edit["range"]["start"]["character"]) == static_cast<i64>(loop.find('{')));
}

TEST_CASE("a copied capture of a move-only value can be moved in or borrowed") {
    const auto actions =
        actions_for(std::string{"@[move_only] const Conn = struct { fd: i32 };\n"
                                "const look = fn(c: &Conn): i32 { return c.fd; };\n"
                                "pub const main = fn(): i32 {\n"
                                "    let c: Conn = .{ .fd = 4 };\n"
                                "    let get = fn(): i32 |c| { return look(&c); };\n"
                                "    return get();\n"
                                "};\n"});
    INFO(actions.dump());
    const auto moved = edit_of(titled(actions, "Move 'c' into the closure with 'move c'"));
    CHECK(moved["newText"] == "move c");
    CHECK(read<i64>(moved["range"]["start"]["line"]) == 4);
    const auto borrowed = edit_of(titled(actions, "Borrow 'c' with '&c'"));
    CHECK(borrowed["newText"] == "&c");
}

} // namespace ghoti::tests
