#include "driver/cmd/lsp/code_actions.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// Tokens a missing-token diagnostic can be fixed by inserting verbatim
constexpr std::array<std::string_view, 6> INSERTABLE_TOKENS{";", "}", ")", "]", ":", ","};

// A missing-token diagnostic reads "Expected '<spelling>', found ..."
[[nodiscard]] auto expected_spelling(std::string_view message) -> stdx::option<std::string_view> {
    constexpr std::string_view prefix{"Expected '"};
    if (!message.starts_with(prefix)) { return stdx::none; }
    const auto rest{stdx::string::substr(message, prefix.size())};
    const auto close{rest.find("',")};
    if (close == std::string_view::npos) { return stdx::none; }
    return stdx::string::substr(rest, 0, close);
}

auto replacing_fix(std::string_view   title,
                   const std::string& uri,
                   json               range,
                   std::string_view   text,
                   json_view          diagnostic) -> json {
    auto edits = json::array();
    edits.push_back({{"range", std::move(range)}, {"newText", std::string{text}}});

    auto changes = json::object();
    changes.set(uri, std::move(edits));
    auto diagnostics = json::array();
    diagnostics.push_back(diagnostic);

    return {
        {"title", std::string{title}},
        {"kind", "quickfix"},
        {"diagnostics", std::move(diagnostics)},
        {
            "edit",
            {
                {"changes", std::move(changes)},
            },
        },
    };
}

auto quick_fix(std::string_view   title,
               const std::string& uri,
               json_view          insert_at,
               std::string_view   insert_text,
               json_view          diagnostic) -> json {
    return replacing_fix(
        title, uri, {{"start", insert_at}, {"end", insert_at}}, insert_text, diagnostic);
}

// The `n`th single-quoted name in a message
[[nodiscard]] auto quoted_name(std::string_view message, usize n)
    -> stdx::option<std::string_view> {
    usize at{0};
    for (usize i{0}; i <= n; ++i) {
        const auto open{message.find('\'', at)};
        if (open == std::string_view::npos) { return stdx::none; }
        const auto close{message.find('\'', open + 1)};
        if (close == std::string_view::npos) { return stdx::none; }
        if (i == n) { return stdx::string::substr(message, open + 1, close - open - 1); }
        at = close + 1;
    }
    return stdx::none;
}

[[nodiscard]] auto before(source_location lhs, source_location rhs) -> bool {
    return lhs.line < rhs.line || (lhs.line == rhs.line && lhs.column <= rhs.column);
}

// Adds `entry` to a literal's capture clause, or gives it one with that entry alone
[[nodiscard]] auto add_capture(const std::string&        uri,
                               const mod::module_t&      module,
                               const ast::function_expr& fn,
                               std::string_view          title,
                               std::string_view          entry,
                               json_view                 diagnostic) -> json {
    const auto& tree{module.ast};
    if (!fn.captures.empty()) {
        const auto& last{fn.captures.back()};
        const auto  end{last.init ? tree.end_location_of(ast::node_id{*last.init})
                                  : tree.end_location_of(ast::node_id{last.name})};
        const auto  at = client_position(module.source, end);
        return quick_fix(title, uri, at, fmt::format(", {}", entry), diagnostic);
    }
    const auto at = client_position(module.source, tree.location_of(ast::node_id{*fn.body}));
    return quick_fix(title, uri, at, fmt::format("|{}| ", entry), diagnostic);
}

} // namespace

auto capture_actions(const std::string& uri, const mod::module_t& module, json_view diagnostics)
    -> request_result<json> {
    PROFILE_FUNCTION();
    auto        out = json::array();
    const auto& tree{module.ast};
    for (const auto& diag : diagnostics) {
        const auto code{diag.value("code", std::string{})};
        const auto message{diag.value("message", std::string{})};
        const auto range{diag.member("range")};
        const auto start{TRY(source_position(module.source, range.member("start")))};
        const auto end{TRY(source_position(module.source, range.member("end")))};

        // A stale copy: share the variable, or keep the copy on purpose
        if (code == "STALE_CAPTURE") {
            const auto name{quoted_name(message, 0)};
            const auto closure{quoted_name(message, 1)};
            if (!name || !closure) { continue; }
            stdx::option<const ast::function_expr&> literal;
            for (const auto id : tree.nodes_of<ast::function_expr>()) {
                const auto& fn{tree.get_as<ast::function_expr>(id)};
                if (!fn.body || !fn.declaring_decl || !before(tree.location_of(id), start)) {
                    continue;
                }
                const auto decl{tree.get_as_opt<ast::decl_stmt>(*fn.declaring_decl)};
                if (decl && tree.get_as<ast::identifier_expr>(decl->name).name == *closure) {
                    literal.emplace(fn);
                }
            }
            if (!literal) { continue; }
            out.push_back(add_capture(uri,
                                      module,
                                      *literal,
                                      fmt::format("Share '{0}' with '&{0}'", *name),
                                      fmt::format("&{}", *name),
                                      diag));
            out.push_back(add_capture(uri,
                                      module,
                                      *literal,
                                      fmt::format("Keep the copy of '{0}' with '{0}'", *name),
                                      *name,
                                      diag));
            continue;
        }

        // A closure that borrows one capture escapes: copy that capture instead
        if (code == "ILLEGAL_CLOSURE_ESCAPE") {
            const auto name{quoted_name(message, 0)};
            if (!name || message.find("' from its enclosing") == std::string::npos) { continue; }
            for (const auto id : tree.nodes_of<ast::function_expr>()) {
                const auto& fn{tree.get_as<ast::function_expr>(id)};
                const auto  at{tree.location_of(id)};
                if (!fn.body || !before(start, at) || !before(at, end)) { continue; }
                const auto listed{std::ranges::find_if(fn.captures, [&](const auto& entry) {
                    return tree.get_as<ast::identifier_expr>(entry.name).name == *name;
                })};
                const auto title{fmt::format("Copy '{}' into the closure", *name)};
                if (listed == fn.captures.end()) {
                    out.push_back(add_capture(uri, module, fn, title, *name, diag));
                    break;
                }

                // `&n` or `&mut n` becomes `n`
                const auto  name_at{tree.location_of(ast::node_id{listed->name})};
                const usize prefix{listed->how == ast::closure_capture::mode::SHARED       ? 1U
                                   : listed->how == ast::closure_capture::mode::SHARED_MUT ? 5U
                                                                                           : 0U};
                const source_location entry_at{name_at.line, name_at.column - prefix};
                const auto            entry_end{tree.end_location_of(ast::node_id{listed->name})};
                out.push_back(replacing_fix(title,
                                            uri,
                                            {{"start", client_position(module.source, entry_at)},
                                             {"end", client_position(module.source, entry_end)}},
                                            *name,
                                            diag));
                break;
            }
        }
    }
    return out;
}

auto code_actions(const std::string& uri, json_view diagnostics) -> request_result<json> {
    PROFILE_FUNCTION();
    auto out = json::array();

    for (const auto& diag : diagnostics) {
        const auto code{diag.value("code", std::string{})};
        const auto message{diag.value("message", std::string{})};
        const auto start{diag.member("range").at_opt("start")};
        if (!start) { return invalid_params("a diagnostic's range has a start"); }

        const auto spelling{code == "UNEXPECTED_TOKEN" ? expected_spelling(message) : stdx::none};
        if (spelling && std::ranges::contains(INSERTABLE_TOKENS, *spelling)) {
            out.push_back(quick_fix(
                "Insert missing '" + std::string{*spelling} + "'", uri, *start, *spelling, diag));
        } else if (code == "ILLEGAL_DECL_MODIFIERS" &&
                   message == "Exactly one of 'const', 'let' or 'let mut' may be used; found 0") {
            out.push_back(quick_fix("Add 'const'", uri, *start, "const ", diag));
            out.push_back(quick_fix("Add 'let'", uri, *start, "let ", diag));
            out.push_back(quick_fix("Add 'let mut'", uri, *start, "let mut ", diag));
        }
    }

    return out;
}

} // namespace ghoti::lsp
