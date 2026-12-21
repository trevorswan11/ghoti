#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("completion_items lists keywords and top-level declarations") {
    constexpr std::string_view source{"pub const answer = 42;\n"
                                      "pub const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                                      "pub const point = struct { x: i32, y: i32 };\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Where `42` is written, an expression
    const auto items = lsp::completion_items(*module, {0, 19});
    CHECK(lsp::has_field(items, "label", "fn"));        // keyword
    CHECK(lsp::has_field(items, "label", "answer"));    // top-level constant
    CHECK(lsp::has_field(items, "label", "add"));       // top-level function
    CHECK(lsp::has_field(items, "label", "point"));     // top-level struct
    CHECK(lsp::has_field(items, "label", "@typeName")); // builtin
    CHECK(lsp::has_field(items, "label", "@as"));       // builtin
    CHECK(lsp::has_field(items, "label", "@cfg"));      // special-form builtin

    // `async` and `gen` come with the `fn` they're written before
    CHECK(lsp::has_field(items, "label", "async gen fn"));

    // `move` is offered where the name it takes can follow
    CHECK(lsp::has_field(items, "label", "move"));

    // A builtin carries its signature and documentation from the builtin table
    CHECK(lsp::has_field(items, "detail", "@as(comptime T: type, expression: auto): T"));
    CHECK(lsp::has_field(items, "detail", "@cfgValue(predicate): bool"));
}

TEST_CASE("completion_items offers the keywords and names that fit where the cursor is") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_scoped.gh"};
    CHECK(loader.add("util.gh", "pub const LIMIT = 10;\n"));
    CHECK(loader.add(path,
                     "import \"util.gh\" as util;\n"
                     "const Point = struct { x: i32 };\n"
                     "const Maker = fn(comptime T: type): type { return struct { v: T }; };\n"
                     "const LIMIT = 3;\n"
                     "const twice = fn(comptime T: type, n: T): T {\n"
                     "    let local: T = n;\n"
                     "    \n"
                     "    return local + n;\n"
                     "};\n"
                     "\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto has{[](const lsp::json& items, std::string_view label) {
        return lsp::has_field(items, "label", label);
    }};

    // The module's top level: what a declaration starts with, and no names
    const auto top = lsp::completion_items(*module, {9, 0});
    CHECK(has(top, "const"));
    CHECK(has(top, "pub"));
    CHECK(has(top, "import"));
    CHECK(has(top, "@cfg"));
    CHECK_FALSE(has(top, "return"));
    CHECK_FALSE(has(top, "Point"));
    CHECK_FALSE(has(top, "@as"));

    // The start of a statement in a body
    const auto statement = lsp::completion_items(*module, {6, 4});
    CHECK(has(statement, "let"));
    CHECK(has(statement, "return"));
    CHECK(has(statement, "if"));
    CHECK(has(statement, "local"));
    CHECK(has(statement, "util"));
    CHECK(has(statement, "builtin"));
    CHECK_FALSE(has(statement, "pub"));
    CHECK_FALSE(has(statement, "mut"));

    // Inside an expression, after `local + `
    const auto expression = lsp::completion_items(*module, {7, 19});
    CHECK(has(expression, "n"));
    CHECK(has(expression, "LIMIT"));
    CHECK(has(expression, "if"));
    CHECK(has(expression, "true"));
    CHECK(has(expression, "@as"));
    CHECK_FALSE(has(expression, "let"));
    CHECK_FALSE(has(expression, "return"));

    // A type, after the `:` of `local`
    const auto type = lsp::completion_items(*module, {5, 15});
    CHECK(has(type, "Point"));
    CHECK(has(type, "Maker"));
    CHECK(has(type, "T"));
    CHECK(has(type, "usize"));
    CHECK(has(type, "fn"));
    CHECK(has(type, "mut"));
    CHECK(has(type, "util"));
    CHECK(has(type, "@TypeOf"));
    CHECK_FALSE(has(type, "LIMIT"));
    CHECK_FALSE(has(type, "twice"));
    CHECK_FALSE(has(type, "n"));
    CHECK_FALSE(has(type, "local"));
    CHECK_FALSE(has(type, "return"));
    CHECK_FALSE(has(type, "true"));
    CHECK_FALSE(has(type, "@as"));
}

TEST_CASE("completion after a `for` loop's captures offers only `.await`") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_await.gh"};
    constexpr std::string_view  typed{"    for (items(3), 0..) |v, i| ."};
    CHECK(loader.add(path,
                     std::string{"const items = async gen fn(n: i32): i32 { yield n; };\n"
                                 "pub const use = async fn(): void {\n"} +
                         std::string{typed} + "\n};\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{session->analyze(path)};
    REQUIRE(module);
    const auto items = lsp::completion_items(**module, {2, static_cast<u32>(typed.size())});
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(items.size() == 1);
    CHECK(lsp::has_field(items, "label", "await"));
}

TEST_CASE("completion items are ranked, tagged, and resolved to their documentation") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_rich.gh"};
    CHECK(loader.add("util.gh", "pub const LIMIT = 10;\n"));
    CHECK(loader.add(path,
                     "import \"util.gh\" as util;\n"
                     "/// Adds two numbers\n"
                     "const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                     "@[deprecated(\"use add\")]\n"
                     "const old = fn(): i32 { return 0; };\n"
                     "const LIMIT: i32 = 3;\n"
                     "pub const main = fn(): i32 {\n"
                     "    let local = 1;\n"
                     "    \n"
                     "    return local + add(1, 2);\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto items = lsp::completion_items(*module, {8, 4});
    const auto item{[&](std::string_view label) {
        for (const auto candidate : items) {
            if (read<std::string>(candidate["label"]) == label) { return lsp::json{candidate}; }
        }
        FAIL("no item is labeled " << label);
        return lsp::json{};
    }};
    const auto sorts{[&](std::string_view label) { return item(label).value("sortText", ""); }};
    const auto resolved{[&](std::string_view label) {
        const auto found = item(label);
        return lsp::resolve_completion(
            session->get_manager(), session->get_ctx().user_type_names, found.view());
    }};

    // The nearest names sort first: a local, a declaration, a module, a keyword, a builtin
    CHECK(sorts("local") < sorts("add"));
    CHECK(sorts("add") < sorts("util"));
    CHECK(sorts("util") < sorts("return"));
    CHECK(sorts("return") < sorts("@as"));

    const auto doc_of{[&](std::string_view label) {
        const auto found = resolved(label);
        return found.member("documentation").value("value", "");
    }};
    const auto detail_of{[&](std::string_view label) {
        const auto found = resolved(label);
        return found.value("detail", "");
    }};

    // Only what's deprecated is tagged so
    const auto old = item("old");
    const auto add = item("add");
    const auto as  = item("@as");
    CHECK(old.member("tags").size() == 1);
    CHECK_FALSE(add.contains("tags"));

    // Documentation isn't in the list, and comes when an item is resolved
    CHECK_FALSE(add.contains("documentation"));
    CHECK_FALSE(as.contains("documentation"));
    CHECK(doc_of("add") == "Adds two numbers");
    CHECK(doc_of("old") == "**Deprecated**: use add");
    CHECK(doc_of("@as").contains("Coerces"));
    CHECK(detail_of("LIMIT") == "i32 = 3");
    CHECK(detail_of("local") == "comptime_int");
    // A keyword has nothing to add
    CHECK(doc_of("return").empty());
}

TEST_CASE("a function's completion inserts its parenthesis as a snippet") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_snippets.gh"};
    constexpr std::string_view  source{"const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                                       "const LIMIT = 3;\n"
                                       "pub const main = fn(): i32 {\n"
                                       "    return LIMIT + (1);\n"
                                       "};\n"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto at{[&](source_location target, std::string_view label) {
        const auto listed = lsp::completion_items(*module, target);
        const auto items  = lsp::with_call_snippets(listed.view(), source, target);
        for (const auto candidate : items) {
            if (read<std::string>(candidate["label"]) == label) { return lsp::json{candidate}; }
        }
        FAIL("no item is labeled " << label);
        return lsp::json{};
    }};

    // Before `LIMIT`, where nothing is called yet
    const auto add = at({3, 11}, "add");
    CHECK(add.value("insertText", "") == "add($0)");
    CHECK(add.value("insertTextFormat", 0) == 2);
    const auto as = at({3, 11}, "@as");
    CHECK(as.member("textEdit").value("newText", "") == "@as($0)");

    // A constant isn't called, and neither is a special form by its name alone
    const auto limit = at({3, 11}, "LIMIT");
    const auto cfg   = at({3, 11}, "@cfg");
    CHECK_FALSE(limit.contains("insertText"));
    CHECK(cfg.member("textEdit").value("newText", "") == "@cfg");

    // Right before a `(` that's already written
    const auto called = at({3, 19}, "add");
    CHECK_FALSE(called.contains("insertText"));
}

TEST_CASE("completion_items still surfaces valid top-level declarations around a syntax error") {
    constexpr std::string_view source{"pub const before = 1;\n"
                                      "pub const broken = before.;\n"
                                      "pub const after = 2;\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_broken.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    // The LSP's analysis_session tolerates the syntax error and still runs sema over
    CHECK_FALSE(module->is_errored());
    CHECK_FALSE(module->parse_diagnostics.empty());

    // Where `2` is written
    const auto items = lsp::completion_items(*module, {2, 18});
    CHECK(lsp::has_field(items, "label", "before"));
    CHECK(lsp::has_field(items, "label", "after"));
    // A declaration that got as far as its name still declares it
    CHECK(lsp::has_field(items, "label", "broken"));
}

TEST_CASE("completion_items surfaces function parameters and preceding locals in scope") {
    constexpr std::string_view source{
        "pub const unrelated = fn(other_param: i32): i32 { return other_param; };\n"
        "pub const add = fn(a: i32, b: i32): i32 {\n"
        "    const sum = a + b;\n"
        "    return sum;\n"
        "};\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_locals.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Position inside add's body, on the blank line just before `return sum;`
    const auto items = lsp::completion_items(*module, {3, 4});
    CHECK(lsp::has_field(items, "label", "a"));
    CHECK(lsp::has_field(items, "label", "b"));
    CHECK(lsp::has_field(items, "label", "sum"));
    CHECK_FALSE(lsp::has_field(items, "label", "other_param"));
}

TEST_CASE("completion_items offers a local only where it's in scope") {
    constexpr std::string_view source{"pub const main = fn(count: i32): i32 {\n"
                                      "    let total = count;\n"
                                      "    if (total > 1) {\n"
                                      "        let inner = total;\n"
                                      "        _ = inner;\n"
                                      "    }\n"
                                      "    let sum = total + 1;\n"
                                      "    let later = sum;\n"
                                      "    return later;\n"
                                      "};\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_scopes.gh"};
    CHECK(loader.add(path, std::string{source}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto count_of{[](const lsp::json& items, std::string_view label) {
        usize found{0};
        for (const auto& item : items) {
            if (item["label"].dump() == fmt::format("\"{}\"", label)) { ++found; }
        }
        return found;
    }};

    // Inside the `if`, its local is offered with the function's
    const auto inside = lsp::completion_items(*module, {4, 8});
    CHECK(count_of(inside, "inner") == 1);
    CHECK(count_of(inside, "total") == 1);
    CHECK(count_of(inside, "count") == 1);
    CHECK(count_of(inside, "later") == 0);

    // After it, the block's local is gone, and a local isn't offered in its own initializer
    const auto after = lsp::completion_items(*module, {7, 16});
    CHECK(count_of(after, "inner") == 0);
    CHECK(count_of(after, "total") == 1);
    CHECK(count_of(after, "sum") == 1);
    CHECK(count_of(after, "later") == 0);
}

TEST_CASE("completion_items offers attribute names inside an attribute list") {
    constexpr std::string_view source{
        "@[vis] export const f = fn(): i32 { return 1; };\n"
        "@[visibility(.hid)] export const g = fn(): i32 { return 2; };\n"
        "@[inline(.)] const h = fn(): i32 { return 3; };\n"
        "@[deprecated(\"a [b] (c\"), ] const k = 4;\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_attributes.gh"};
    CHECK(loader.add(path, std::string{source}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Only attribute names after `@[`, not keywords or declarations
    const auto names = lsp::completion_items(*module, {0, 5});
    CHECK(lsp::has_field(names, "label", "visibility"));
    CHECK(lsp::has_field(names, "label", "inline"));
    CHECK(lsp::has_field(names, "label", "deprecated"));
    CHECK_FALSE(lsp::has_field(names, "label", "const"));
    CHECK_FALSE(lsp::has_field(names, "label", "f"));

    // The enum variants inside an enum-valued attribute's parentheses
    const auto visibilities = lsp::completion_items(*module, {1, 17});
    CHECK(lsp::has_field(visibilities, "label", "hidden"));
    CHECK(lsp::has_field(visibilities, "label", "protected"));
    CHECK_FALSE(lsp::has_field(visibilities, "label", "always"));
    const auto inlining = lsp::completion_items(*module, {2, 10});
    CHECK(lsp::has_field(inlining, "label", "always"));
    CHECK_FALSE(lsp::has_field(inlining, "label", "hidden"));

    // Brackets and parentheses inside a string don't close or open anything
    const auto after_string = lsp::completion_items(*module, {3, 25});
    CHECK(lsp::has_field(after_string, "label", "align"));

    // Past the list, ordinary completion resumes
    const auto body = lsp::completion_items(*module, {0, 40});
    CHECK(lsp::has_field(body, "label", "const"));
}

TEST_CASE("attribute_context_at sees the word under the cursor") {
    constexpr std::string_view source{"@[visibility(.hidden)] export let f = 1;"};
    const auto                 on_name{UNWRAP(lsp::attribute_context_at(source, {0, 5}))};
    CHECK(on_name.word == "visibility");
    CHECK_FALSE(on_name.in_args_of);

    const auto on_arg{UNWRAP(lsp::attribute_context_at(source, {0, 16}))};
    CHECK(on_arg.word == "hidden");
    CHECK(on_arg.after_dot);
    CHECK(on_arg.in_args_of == ast::attribute_kind::VISIBILITY);

    CHECK_FALSE(lsp::attribute_context_at(source, {0, 30}));
}

TEST_CASE(
    "completion_items offers nothing in a comment or a string, and only members after a dot") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_places.gh"};
    CHECK(loader.add(path,
                     "/// Adds one. Then returns\n"
                     "pub const bump = fn(n: i32): i32 {\n"
                     "    const text = \"a.b\";\n"
                     "    return n. + 1;\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // After the period of a doc comment's sentence, and inside a string
    const auto comment = lsp::completion_items(*module, {0, 13});
    CHECK(comment.is_array());
    CHECK(comment.empty());
    CHECK(lsp::completion_items(*module, {2, 20}).empty());

    // No keyword or builtin follows a `.`
    const auto member = lsp::completion_items(*module, {3, 13});
    CHECK_FALSE(lsp::has_field(member, "label", "as"));
    CHECK_FALSE(lsp::has_field(member, "label", "@as"));
}

TEST_CASE("completion_items replaces the `@` a builtin was typed with") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_builtins.gh"};
    CHECK(loader.add(path,
                     "pub const main = fn(): i32 {\n"
                     "    return @intC\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto items = lsp::completion_items(*module, {1, 16});
    REQUIRE_FALSE(items.empty());
    CHECK_FALSE(lsp::has_field(items, "label", "const"));
    CHECK_FALSE(lsp::has_field(items, "label", "main"));
    for (const auto item : items) {
        if (read<std::string>(item["label"]) != "@intCast") { continue; }
        const auto& edit{item["textEdit"]};
        CHECK(read<std::string>(edit["newText"]) == "@intCast");
        CHECK(read<usize>(edit["range"]["start"]["character"]) == 11);
        CHECK(read<usize>(edit["range"]["end"]["character"]) == 16);
        CHECK(read<usize>(edit["range"]["start"]["line"]) == 1);
    }
    CHECK(lsp::has_field(items, "label", "@intCast"));
}

TEST_CASE("completion_items offers the compile-time heap builtins") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_heap.gh"};
    CHECK(loader.add(path,
                     "pub const main = fn(): i32 {\n"
                     "    @compti\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto items = lsp::completion_items(*module, {1, 11});
    CHECK(lsp::has_field(items, "label", "@comptimeAlloc"));
    CHECK(lsp::has_field(items, "label", "@comptimeFree"));
}

TEST_CASE("completion_items offers the variants a match pattern position can name") {
    constexpr std::string_view pair{
        "    return match (.{ a, c }) { .{ .some(.re), .gr } => 1, _ => 0 };"};
    constexpr std::string_view named{
        "    return match (.{ .left = a, .right = c }) { .{ .right = .bl } => 1, _ => 0 };"};
    constexpr std::string_view  items_line{"    return match (xs) { .{ _, .gr } => 1, _ => 0 };"};
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_patterns.gh"};
    CHECK(loader.add(path,
                     fmt::format("pub const C = enum {{ red, green, blue }};\n"
                                 "pub const O = union(enum) {{ none: void, some: C }};\n"
                                 "pub const f = fn(a: O, c: C, xs: [2]C): i32 {{\n"
                                 "{}\n{}\n{}\n}};\n",
                                 pair,
                                 named,
                                 items_line)));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto after{[&](u32 line, std::string_view text, std::string_view word) {
        const auto at{static_cast<u32>(text.find(word) + word.size())};
        return lsp::completion_items(*module, {line, at});
    }};

    // A variant's payload, the second value of the list, a named value, and an array element
    const auto payload = after(3, pair, ".re");
    CHECK(lsp::has_field(payload, "label", "red"));
    CHECK_FALSE(lsp::has_field(payload, "label", "const"));
    const auto second = after(3, pair, ".gr");
    CHECK(lsp::has_field(second, "label", "green"));
    CHECK_FALSE(lsp::has_field(second, "label", "some"));
    CHECK(lsp::has_field(after(4, named, ".bl"), "label", "blue"));
    CHECK(lsp::has_field(after(5, items_line, ".gr"), "label", "green"));

    // The first value's own variants
    const auto first = after(3, pair, ".so");
    CHECK(lsp::has_field(first, "label", "some"));
    CHECK(lsp::has_field(first, "label", "none"));
}

TEST_CASE("completion_items offers only enclosing locals inside a capture clause") {
    constexpr std::string_view  clause{"    let g = fn(): i32 |&target, cou| { return target; };"};
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_completion_clause.gh"};
    CHECK(loader.add(path,
                     fmt::format("pub const f = fn(): void {{\n    let target: i32 = 1;\n    let "
                                 "count: i32 = 0;\n{}\n}};\n",
                                 clause)));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto at{static_cast<u32>(clause.find("cou") + 3)};
    const auto items = lsp::completion_items(*module, {3, at});
    CHECK(lsp::has_field(items, "label", "count"));
    CHECK(lsp::has_field(items, "label", "target"));
    CHECK_FALSE(lsp::has_field(items, "label", "const"));
}

} // namespace ghoti::tests
