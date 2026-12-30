#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "helpers/json_read.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto lsp_argv(std::string debounce_ms) -> mock_argv {
    return mock_argv{std::vector<std::string>{
        ghoti_binary_path().string(), "lsp", "--debounce-ms", std::move(debounce_ms)}};
}

} // namespace

TEST_CASE("ghoti lsp answers initialize/didOpen/hover/shutdown over a real child process") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["hoverProvider"]));
    CHECK(read<i32>(init_resp["result"]["capabilities"]["textDocumentSync"]) ==
          std::to_underlying(lsp::document_sync_kind::INCREMENTAL));

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e.gh"};
    constexpr std::string_view text{"pub const x = 5;\npub const y = x + 1;\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(diag_note["method"] == "textDocument/publishDiagnostics");
    CHECK(diag_note["params"]["diagnostics"].empty());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/hover"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", uri}}},
                                   {
                                       "position",
                                       {
                                           {"line", 1},
                                           {"character", 14},
                                       },
                                   },
                               },
                           },
                       });
    const auto hover_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<std::string>(hover_resp["result"]["contents"]["value"])
              .contains(": comptime_int = 5"));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp answers malformed messages with JSON-RPC errors and keeps serving") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());
    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"},
                        {"id", 1},
                        {"method", "initialize"},
                        {"params",
                         {{"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                          {"capabilities", lsp::json::object()}}}});
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp["id"] == 1);

    constexpr std::string_view bad_body{"{not json"};
    proc.stdin_stream() << fmt::format("Content-Length: {}\r\n\r\n{}", bad_body.size(), bad_body);
    proc.stdin_stream().flush();
    const auto parse_error = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(parse_error["error"]["code"] == lsp::error_code::PARSE_ERROR);
    CHECK(parse_error["id"].is_null());

    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"id", 4}});
    const auto invalid_request = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(invalid_request["error"]["code"] == lsp::error_code::INVALID_REQUEST);
    CHECK(invalid_request["id"] == 4);

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["id"] == 5);
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp hover surfaces a `///` doc comment on an enum variant and its uses") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_field_doc.gh"};
    constexpr std::string_view text{R"(pub const Color = enum : u32 {
    /// The warm one.
    red = 1u32,
    blue = 2u32, /// the cool one
};
pub const Stat = struct {
    dev: i32, /// device id
    mode: u16,
};
pub const main = fn(): i32 {
    return if (Color.red == Color.red) 0 else 1;
};
pub const make = fn(): i32 { const s = Stat{ .dev = 1, .mode = 2 }; return s.dev; };
pub const Pt = struct {
    x: i32,
    /// Builds a Pt.
    pub const of = fn(a: i32, b: i32): Pt { return .{ .x = a + b }; };
};
pub const build = fn(): i32 { const t: Pt = .of(1, 2); return t.x; };
pub const K = enum { lo, hi };
pub const Wrap = fn(comptime k: K): type {
    return struct {
        n: i32,
        /// Bumps n.
        pub const bump = fn(&mut self): i32 { self.n += 1; return self.n; };
    };
};
pub const wrap = fn(comptime k: K): Wrap(k) { return .{ .n = 0 }; };
pub const run = fn(): i32 { let mut w = wrap(.hi); return w.bump(); };
)"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));

    const auto hover_at = [&](i32 id, i32 line, i32 character) -> std::string {
        lsp::write_message(proc.stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/hover"},
                               {"params",
                                {{"textDocument", {{"uri", uri}}},
                                 {"position", {{"line", line}, {"character", character}}}}},
                           });
        const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        return read<std::string>(response["result"]["contents"]["value"]);
    };

    // A leading `///` on the variant's own declaration, hover leads with `<name>: <type>` ...
    const auto red_decl{hover_at(2, 2, 5)};
    CHECK(red_decl.contains("The warm one."));
    CHECK(red_decl.contains("red:"));
    // ... the same doc reaches a `Color.red` use site ...
    CHECK(hover_at(3, 10, 21).contains("The warm one."));
    // ... a trailing same-line `///` on a variant and on a struct field is surfaced too.
    CHECK(hover_at(4, 3, 5).contains("the cool one"));
    CHECK(hover_at(5, 6, 5).contains("device id"));
    // A local of a declared struct type hovers as the type's name (#704)
    CHECK(hover_at(6, 12, 35).contains("const s: Stat"));
    // A local set by `.of(...)` hovers as its own type, and `.of` as the member it calls (#730)
    CHECK(hover_at(7, 18, 36).contains("const t: Pt"));
    const auto member{hover_at(8, 18, 45)};
    CHECK(member.contains("Builds a Pt."));
    CHECK(member.contains("fn(a: i32, b: i32)"));
    // An untyped `let mut` hovers as the type its initializer gives it, a type constructor's
    // enum argument as its variant, and a method call as the method (#733)
    CHECK(hover_at(10, 28, 36).contains("let mut w: Wrap(.hi)"));
    const auto method{hover_at(11, 28, 60)};
    CHECK(method.contains("Bumps n."));
    CHECK(method.contains("pub const bump = fn(self: &mut Wrap(.hi)): i32"));

    // `.of(...)`'s argument count is reported on the call, not the whole statement
    constexpr std::string_view bad_uri{"file:///test_e2e_implicit_call.gh"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {"params",
                            {{"textDocument",
                              {{"uri", bad_uri},
                               {"languageId", "ghoti"},
                               {"version", 1},
                               {"text",
                                "const Pt = struct {\n    x: i32,\n    pub const of = fn(a: i32, "
                                "b: i32): Pt { return .{ .x = a + b }; };\n};\npub const main = "
                                "fn(): i32 { const t: Pt = .of(1); return t.x; };\n"}}}}},
                       });
    // The server normalizes the URI, giving it a drive on Windows, so it's matched by file name
    lsp::json published;
    while (true) {
        published = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        if (published.value("method", "") == "textDocument/publishDiagnostics" &&
            read<std::string>(published["params"]["uri"]).ends_with("/test_e2e_implicit_call.gh")) {
            break;
        }
    }
    const auto& diags{published["params"]["diagnostics"]};
    REQUIRE(diags.size() == 1);
    CHECK(diags[0]["range"]["start"] == lsp::json{{"line", 4}, {"character", 43}});
    CHECK(diags[0]["range"]["end"] == lsp::json{{"line", 4}, {"character", 46}});

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "shutdown"}});
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp hover surfaces the `builtin` module's doc comments") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_builtin_doc.gh"};
    constexpr std::string_view text{R"(pub const main = fn(): i32 {
    let set: builtin.CpuFeatureSet = .{};
    _ = set;
    return if (builtin.cpu.model.len == 0) 1 else 0;
};
const mode = builtin.CallModifier.never_inline;
)"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));

    const auto hover_at = [&](i32 id, i32 line, i32 character) -> std::string {
        lsp::write_message(proc.stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/hover"},
                               {"params",
                                {{"textDocument", {{"uri", uri}}},
                                 {"position", {{"line", line}, {"character", character}}}}},
                           });
        const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        return read<std::string>(response["result"]["contents"]["value"]);
    };

    CHECK(hover_at(2, 1, 24).contains("A set of the target architecture's `CpuFeature`s"));
    CHECK(hover_at(3, 3, 25).contains("The CPU code is generated for"));
    CHECK(hover_at(4, 5, 40).contains("Prevents inlining at this call site"));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "shutdown"}});
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp shows default parameter values and hides their wrappers") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_default_params.gh"};
    constexpr std::string_view text{R"(const scale = 3;
const area = fn(w: i32, h: i32 = w * scale): i32 { return w * h; };
pub const main = fn(): i32 {
    return area(2);
};
)"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));

    const auto hover_at = [&](i32 id, i32 line, i32 character) -> std::string {
        lsp::write_message(proc.stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/hover"},
                               {"params",
                                {{"textDocument", {{"uri", uri}}},
                                 {"position", {{"line", line}, {"character", character}}}}},
                           });
        const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        return read<std::string>(response["result"]["contents"]["value"]);
    };

    // The call site names the declaration, defaults and all
    CHECK(hover_at(2, 3, 12).contains("const area = fn(w: i32, h: i32 = w * scale): i32"));
    // A name inside a default resolves like any other use, and an untyped constant shows its own
    // type
    CHECK(hover_at(3, 1, 39).contains("const scale: comptime_int = 3"));

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 5},
                           {"method", "textDocument/documentSymbol"},
                           {"params", {{"textDocument", {{"uri", uri}}}}},
                       });
    const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto symbols  = response["result"];
    CHECK(symbols.size() == 3); // scale, area, main; not __ghoti_area@default1
    CHECK_FALSE(lsp::has_field(symbols, "name", "__ghoti_area@default1"));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "shutdown"}});
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp hover names a callable's parameters") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_param_names.gh"};
    constexpr std::string_view text{
        R"(const add = fn(lhs: i32, rhs: i32): i32 { return lhs + rhs; };
const Callback = fn(code: i32): bool;
const Handler = struct { on_event: Callback, raw: fn(value: i32): void };
const run = fn(cb: fn(n: i32): i32, h: Handler): i32 {
    let ok = h.on_event(cb(1));
    h.raw(add(2, 3));
    return if (ok) 1 else 0;
};
pub const main = fn(): i32 { return 0; };
)"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));

    const auto hover_at = [&](i32 id, i32 line, i32 character) -> std::string {
        lsp::write_message(proc.stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/hover"},
                               {"params",
                                {{"textDocument", {{"uri", uri}}},
                                 {"position", {{"line", line}, {"character", character}}}}},
                           });
        const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        return read<std::string>(response["result"]["contents"]["value"]);
    };

    // A function literal, an erased `fn`-typed param, a field typed through an alias, and a
    // field typed by an inline `fn(...)` all keep the names their declarations wrote
    CHECK(hover_at(2, 5, 10).contains("const add = fn(lhs: i32, rhs: i32): i32"));
    CHECK(hover_at(3, 4, 25).contains("cb: fn(n: i32): i32"));
    CHECK(hover_at(4, 4, 16).contains("on_event: fn(code: i32): bool"));
    CHECK(hover_at(5, 5, 6).contains("raw: fn(value: i32): void"));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "shutdown"}});
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp offers a missing-semicolon quick fix over a real child process") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp["result"]["capabilities"]["codeActionProvider"]["codeActionKinds"][0] ==
          "quickfix");
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_code_action.gh"};
    constexpr std::string_view text{"pub const x = 5\n"}; // missing trailing ';'
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto  diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& diagnostics{diag_note["params"]["diagnostics"]};
    REQUIRE(diagnostics.size() == 1);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/codeAction"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", uri}}},
                                   {"range", diagnostics[0]["range"]},
                                   {
                                       "context",
                                       {
                                           {"diagnostics", diagnostics},
                                       },
                                   },
                               },
                           },
                       });
    const auto  action_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& actions{action_resp["result"]};
    REQUIRE(actions.size() == 1);
    CHECK(actions[0]["title"] == "Insert missing ';'");
    const auto& edits{actions[0]["edit"]["changes"][uri]};
    CHECK(edits[0]["newText"] == ";");

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "shutdown"},
                       });
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});

    const auto exit_code = UNWRAP(proc.close_stdin_and_wait());
    CHECK(exit_code == 0);
}

TEST_CASE("ghoti lsp applies an incremental didChange edit and re-analyzes it") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp.contains("result"));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_incremental.gh"};
    constexpr std::string_view text{"pub const x = 5;\npub const y = x + 1;\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto initial_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(initial_diag["params"]["diagnostics"].empty());

    // A zero-width range past the current end of the document appends new text there
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didChange"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", uri}, {"version", 2}}},
                                   {
                                       "contentChanges",
                                       lsp::json::array({
                                           {
                                               {
                                                   "range",
                                                   {
                                                       {"start", {{"line", 2}, {"character", 0}}},
                                                       {
                                                           "end",
                                                           {
                                                               {"line", 2},
                                                               {"character", 0},
                                                           },
                                                       },
                                                   },
                                               },
                                               {"text", "pub const z = 99;\n"},
                                           },
                                       }),
                                   },
                               },
                           },
                       });
    const auto edited_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(edited_diag["params"]["diagnostics"].empty());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/documentSymbol"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                       },
                                   },
                               },
                           },
                       });
    const auto  symbols_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& symbols{symbols_resp["result"]};
    CHECK(lsp::has_field(symbols, "name", "z"));

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "shutdown"},
                       });
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});

    const auto exit_code = UNWRAP(proc.close_stdin_and_wait());
    CHECK(exit_code == 0);
}

TEST_CASE("ghoti lsp reports both a syntax error and a sema error in the same file") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp.contains("result"));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_mixed_errors.gh"};
    constexpr std::string_view text{"pub const x = 5;\n"
                                    "pub const y = undeclared_thing;\n"
                                    "pub const broken = 1\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto  diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& diagnostics{diag_note["params"]["diagnostics"]};
    REQUIRE(diagnostics.size() == 2);
    const auto has_code = [&](std::string_view code) {
        return std::ranges::any_of(diagnostics, [&](const auto& d) { return d["code"] == code; });
    };
    CHECK(has_code("UNEXPECTED_TOKEN"));      // the missing semicolon
    CHECK(has_code("UNDECLARED_IDENTIFIER")); // the reference to `undeclared_thing`

    // hover on the first `x` still resolves, proving sema actually ran despite the syntax error
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/hover"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", uri}}},
                                   {
                                       "position",
                                       {
                                           {"line", 0},
                                           {"character", 10},
                                       },
                                   },
                               },
                           },
                       });
    const auto hover_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<std::string>(hover_resp["result"]["contents"]["value"])
              .contains(": comptime_int = 5"));

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "shutdown"},
                       });
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp answers workspace/symbol over a real child process") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["workspaceSymbolProvider"]));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_workspace_symbol.gh"};
    constexpr std::string_view text{"pub const findable_thing = 1;\npub const other = 2;\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(diag_note["params"]["diagnostics"].empty());
    // The server normalizes the URI to an absolute form
    const auto canonical_uri = read<std::string>(diag_note["params"]["uri"]);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "workspace/symbol"},
                           {
                               "params",
                               {
                                   {"query", "findable"},
                               },
                           },
                       });
    const auto  symbol_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& symbols{symbol_resp["result"]};
    REQUIRE(symbols.size() == 1);
    CHECK(symbols[0]["name"] == "findable_thing");
    CHECK(symbols[0]["location"]["uri"] == canonical_uri);

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp resolves go-to-definition and references across an import") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["definitionProvider"]));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    // Both files share a directory so the relative import resolves without touching real disk
    constexpr std::string_view helper_uri{"file:///C:/ghoti_e2e_xmod/helper.gh"};
    constexpr std::string_view main_uri{"file:///C:/ghoti_e2e_xmod/main.gh"};
    constexpr std::string_view helper_text{"pub const value = 42;\n"};
    constexpr std::string_view main_text{"import \"helper.gh\" as helper;\n"
                                         "pub const x = helper.value;\n"};

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", helper_uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", helper_text},
                                       },
                                   },
                               },
                           },
                       });
    const auto helper_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(helper_diag["params"]["diagnostics"].empty());
    const auto canonical_helper_uri = read<std::string>(helper_diag["params"]["uri"]);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", main_uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", main_text},
                                       },
                                   },
                               },
                           },
                       });
    // The analysis reaches helper.gh again, but its diagnostics didn't change
    const auto main_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(main_diag["params"]["diagnostics"].empty());
    CHECK(main_diag["params"]["version"] == 1);
    const auto canonical_main_uri = read<std::string>(main_diag["params"]["uri"]);
    REQUIRE(canonical_main_uri != canonical_helper_uri);

    // Line 1, column 21 lands on `value` in `helper.value`
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/definition"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", main_uri}}},
                                   {
                                       "position",
                                       {
                                           {"line", 1},
                                           {"character", 21},
                                       },
                                   },
                               },
                           },
                       });
    const auto def_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(def_resp["result"]["uri"] == canonical_helper_uri);
    CHECK(def_resp["result"]["range"]["start"]["character"] == 10);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "textDocument/references"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", main_uri}}},
                                   {"position", {{"line", 1}, {"character", 21}}},
                                   {
                                       "context",
                                       {
                                           {"includeDeclaration", false},
                                       },
                                   },
                               },
                           },
                       });
    const auto  refs_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& locations{refs_resp["result"]};
    REQUIRE(locations.size() == 1);
    CHECK(locations[0]["uri"] == canonical_main_uri);
    CHECK(locations[0]["range"]["start"]["character"] == 21);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 4},
                           {"method", "textDocument/references"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", helper_uri}}},
                                   {"position", {{"line", 0}, {"character", 10}}},
                                   {
                                       "context",
                                       {
                                           {"includeDeclaration", false},
                                       },
                                   },
                               },
                           },
                       });
    const auto  upstream_refs_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& upstream_locations{upstream_refs_resp["result"]};
    REQUIRE(upstream_locations.size() == 1);
    CHECK(upstream_locations[0]["uri"] == canonical_main_uri);
    CHECK(upstream_locations[0]["range"]["start"]["character"] == 21);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didChange"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", main_uri}, {"version", 2}}},
                                   {
                                       "contentChanges",
                                       lsp::json::array({
                                           {
                                               {"text",
                                                "import \"helper.gh\" as helper;\n"
                                                "pub const x = helper.value;\n"
                                                "pub const y = helper.value;\n"},
                                           },
                                       }),
                                   },
                               },
                           },
                       });
    // Only the edited document's diagnostics are published, for its new version
    const auto edited_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(edited_diag["params"]["uri"] == canonical_main_uri);
    CHECK(edited_diag["params"]["version"] == 2);
    CHECK(edited_diag["params"]["diagnostics"].empty());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 5},
                           {"method", "textDocument/references"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", helper_uri}}},
                                   {"position", {{"line", 0}, {"character", 10}}},
                                   {
                                       "context",
                                       {
                                           {"includeDeclaration", false},
                                       },
                                   },
                               },
                           },
                       });
    const auto  edited_refs_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& edited_locations{edited_refs_resp["result"]};
    REQUIRE(edited_locations.size() == 2);

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp renames a symbol from its upstream importer's usage") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp.contains("result"));
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});

    constexpr std::string_view helper_uri{"file:///C:/ghoti_e2e_rename_xmod/helper.gh"};
    constexpr std::string_view main_uri{"file:///C:/ghoti_e2e_rename_xmod/main.gh"};
    constexpr std::string_view helper_text{"pub const value = 42;\n"};
    constexpr std::string_view main_text{"import \"helper.gh\" as helper;\n"
                                         "pub const x = helper.value;\n"};

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", helper_uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", helper_text},
                                       },
                                   },
                               },
                           },
                       });
    const auto helper_diag          = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto canonical_helper_uri = read<std::string>(helper_diag["params"]["uri"]);

    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params",
          {{"textDocument",
            {{"uri", main_uri}, {"languageId", "ghoti"}, {"version", 1}, {"text", main_text}}}}}});
    // helper.gh's diagnostics didn't change, so only main.gh's are published
    const auto main_diag          = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto canonical_main_uri = read<std::string>(main_diag["params"]["uri"]);
    REQUIRE(canonical_main_uri != canonical_helper_uri);

    // Rename initiated from helper.gh's own declaration must produce an edit for main.gh too
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/rename"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", helper_uri}}},
                                   {"position", {{"line", 0}, {"character", 10}}},
                                   {"newName", "renamed"},
                               },
                           },
                       });
    const auto  rename_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& changes{rename_resp["result"]["changes"]};
    REQUIRE(changes.contains(canonical_main_uri));
    const auto& main_edits{changes[canonical_main_uri]};
    REQUIRE(main_edits.size() == 1);
    CHECK(main_edits[0]["newText"] == "renamed");
    CHECK(main_edits[0]["range"]["start"]["character"] == 21);

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp throttles rapid didChange notifications but stays content-fresh") {
    // A large explicit window so every didChange in the rapid burst below must land inside it
    piped_process proc{lsp_argv("5000")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp.contains("result"));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_throttle.gh"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", "pub const x = 1;\n"},
                                       },
                                   },
                               },
                           },
                       });
    const auto initial_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(initial_diag["params"]["diagnostics"].empty());

    // Five rapid edits, none read in between
    for (i32 i{2}; i <= 6; ++i) {
        const auto text{i == 6 ? std::string{"pub const x = 1;\npub const z = 99;\n"}
                               : fmt::format("pub const x = {};\n", i)};
        lsp::write_message(proc.stdin_stream(),
                           {{"jsonrpc", "2.0"},
                            {"method", "textDocument/didChange"},
                            {"params",
                             {{"textDocument", {{"uri", uri}, {"version", i}}},
                              {"contentChanges", lsp::json::array({{{"text", text}}})}}}});
    }

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/documentSymbol"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                       },
                                   },
                               },
                           },
                       });
    const auto catchup_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    REQUIRE(catchup_diag.contains("method"));
    CHECK(catchup_diag["method"] == "textDocument/publishDiagnostics");
    CHECK(catchup_diag["params"]["diagnostics"].empty());

    const auto symbols_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    REQUIRE(symbols_resp.contains("id"));
    CHECK(symbols_resp["id"] == 2);
    CHECK(lsp::has_field(symbols_resp["result"], "name", "z"));

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "shutdown"},
                       });
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp discovers workspace files and resolves references without opening them") {
    const tempdir dir{"e2e_workspace_scan"};
    dir.write("helper.gh", "pub const value = 42;\n");
    dir.write("main.gh",
              "import \"helper.gh\" as helper;\n"
              "pub const x = helper.value;\n");

    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    const auto workspace_uri{path_utils::path_to_uri(dir.path)};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                                   {
                                       "workspaceFolders",
                                       lsp::json::array({
                                           {
                                               {"uri", workspace_uri},
                                               {"name", "e2e_workspace_scan"},
                                           },
                                       }),
                                   },
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(init_resp.contains("result"));

    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});
    // Clean files nobody opened have nothing to publish, so the next message is the answer

    // Neither file was ever opened
    const auto helper_uri{
        path_utils::path_to_uri(std::filesystem::weakly_canonical(dir.path / "helper.gh"))};
    const auto main_uri{
        path_utils::path_to_uri(std::filesystem::weakly_canonical(dir.path / "main.gh"))};

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/references"},
                           {
                               "params",
                               {
                                   {"textDocument", {{"uri", helper_uri}}},
                                   {"position", {{"line", 0}, {"character", 10}}},
                                   {
                                       "context",
                                       {
                                           {"includeDeclaration", false},
                                       },
                                   },
                               },
                           },
                       });
    const auto  refs_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& locations{refs_resp["result"]};
    REQUIRE(locations.size() == 1);
    CHECK(locations[0]["uri"] == main_uri);
    CHECK(locations[0]["range"]["start"]["character"] == 21);
    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp formats an unformatted document over a real child process") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["documentFormattingProvider"]));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["foldingRangeProvider"]));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["selectionRangeProvider"]));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["inlayHintProvider"]));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["documentRangeFormattingProvider"]));
    CHECK_FALSE(
        read<bool>(init_resp["result"]["capabilities"]["codeLensProvider"]["resolveProvider"]));
    CHECK(init_resp["result"]["capabilities"]["executeCommandProvider"]["commands"][0] ==
          "ghoti.showReferences");
    const auto tokens{init_resp["result"]["capabilities"]["semanticTokensProvider"]};
    CHECK(read<bool>(tokens["range"]));
    CHECK(read<bool>(tokens["full"]["delta"]));
    CHECK(tokens["legend"]["tokenModifiers"].size() == 6);
    CHECK(init_resp["result"]["capabilities"]["documentOnTypeFormattingProvider"]
                   ["firstTriggerCharacter"] == "}");
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});

    constexpr std::string_view uri{"file:///test_e2e_format.gh"};
    constexpr std::string_view text{"pub const x:i32=10;\npub const y:i32=20;\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    const auto diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(diag_note["params"]["diagnostics"].empty());
    const auto canonical_uri = read<std::string>(diag_note["params"]["uri"]);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/formatting"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", canonical_uri},
                                       },
                                   },
                                   {
                                       "options",
                                       {
                                           {"tabSize", 4},
                                           {"insertSpaces", true},
                                       },
                                   },
                               },
                           },
                       });
    const auto  fmt_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto& edits{fmt_resp["result"]};
    REQUIRE(edits.is_array());
    REQUIRE(edits.size() == 1);
    CHECK(edits[0]["newText"] == "pub const x: i32 = 10;\npub const y: i32 = 20;\n");
    CHECK(edits[0]["range"]["start"]["line"] == 0);
    CHECK(edits[0]["range"]["start"]["character"] == 0);
    CHECK(edits[0]["range"]["end"]["line"] == 2);
    CHECK(edits[0]["range"]["end"]["character"] == 0);

    // Document with syntax errors should return null
    constexpr std::string_view broken_uri{"file:///test_e2e_format_broken.gh"};
    constexpr std::string_view broken_text{"pub const broken = ;\n"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", broken_uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", broken_text},
                                       },
                                   },
                               },
                           },
                       });
    // The first document's diagnostics didn't change, so only the broken one's are published
    const auto broken_diag = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK_FALSE(broken_diag["params"]["diagnostics"].empty());
    const auto canonical_broken_uri = read<std::string>(broken_diag["params"]["uri"]);
    REQUIRE(canonical_broken_uri != canonical_uri);

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 3},
                           {"method", "textDocument/formatting"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", canonical_broken_uri},
                                       },
                                   },
                                   {
                                       "options",
                                       {
                                           {"tabSize", 4},
                                           {"insertSpaces", true},
                                       },
                                   },
                               },
                           },
                       });
    const auto broken_fmt_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(broken_fmt_resp["result"].is_null());

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp includes `///` doc comments in hover contents") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"rootUri", nullptr},
                                   {
                                       "capabilities",
                                       lsp::json::object(),
                                   },
                               },
                           },
                       });
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(read<bool>(init_resp["result"]["capabilities"]["hoverProvider"]));
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});

    constexpr std::string_view uri{"file:///test_e2e_doc.gh"};
    constexpr std::string_view text{"/// The magic number.\npub const answer = 42;\n"
                                    "pub const echo = answer;\n"};
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params",
          {{"textDocument",
            {{"uri", uri}, {"languageId", "ghoti"}, {"version", 1}, {"text", text}}}}}});
    const auto diag_note = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(diag_note["method"] == "textDocument/publishDiagnostics");

    // Hover the use of `answer` on the third line.
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 2},
                           {"method", "textDocument/hover"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                       },
                                   },
                                   {
                                       "position",
                                       {
                                           {"line", 2},
                                           {"character", 18},
                                       },
                                   },
                               },
                           },
                       });
    const auto hover_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto value      = read<std::string>(hover_resp["result"]["contents"]["value"]);
    CHECK(hover_resp["result"]["contents"]["kind"] == "markdown");
    CHECK(value.contains("The magic number."));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    const auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    CHECK(shutdown_resp["result"].is_null());
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp hover shows the peer type of a mixed-type binding") {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());

    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"processId", nullptr},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });

    constexpr std::string_view uri{"file:///test_e2e_peer_hover.gh"};
    constexpr std::string_view text{R"(let mut small: i8 = 1;
let mut wide: i64 = 2;
pub const main = fn(): i32 {
    let sum = small + wide;
    let pick = if (small < wide) small else wide;
    return 0;
};
)"};
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));

    const auto hover_at = [&](i32 id, i32 line, i32 character) -> std::string {
        lsp::write_message(proc.stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/hover"},
                               {"params",
                                {{"textDocument", {{"uri", uri}}},
                                 {"position", {{"line", line}, {"character", character}}}}},
                           });
        const auto response = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
        return read<std::string>(response["result"]["contents"]["value"]);
    };

    CHECK(hover_at(2, 3, 9).contains("i64"));
    CHECK(hover_at(3, 4, 9).contains("i64"));

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "shutdown"}});
    CHECK(lsp::read_message(proc.stdout_stream(), std::cerr));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

namespace {

// Renames the emoji identifier from its second use and returns the edits' start columns
auto rename_emoji_columns(lsp::json_view client_capabilities) -> std::vector<i64> {
    piped_process proc{lsp_argv("0")};
    REQUIRE(proc.is_running());
    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"},
                        {"id", 1},
                        {"method", "initialize"},
                        {"params",
                         {{"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                          {"processId", nullptr},
                          {"capabilities", client_capabilities}}}});
    const auto init_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    const auto encoding{read<std::string>(init_resp["result"]["capabilities"]["positionEncoding"])};
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", lsp::json::object()}});

    constexpr std::string_view uri{"file:///C:/ghoti_e2e_unicode/main.gh"};
    const std::string text{"const @\"\xF0\x9F\x98\x80\" = 1;\n"
                           "pub const x = @\"\xF0\x9F\x98\x80\" + @\"\xF0\x9F\x98\x80\";\n"};
    lsp::write_message(
        proc.stdin_stream(),
        {{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params",
          {{"textDocument",
            {{"uri", uri}, {"languageId", "ghoti"}, {"version", 1}, {"text", text}}}}}});
    DISCARD(UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr)));

    // The second use starts at byte 25, which is UTF-16 unit 23
    const i64 second_use{encoding == "utf-8" ? 25 : 23};
    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"},
                        {"id", 2},
                        {"method", "textDocument/rename"},
                        {"params",
                         {{"textDocument", {{"uri", uri}}},
                          {"position", {{"line", 1}, {"character", second_use}}},
                          {"newName", "smile"}}}});
    const auto       rename_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    std::vector<i64> columns;
    for (const auto& [file, edits] : rename_resp["result"]["changes"].items()) {
        for (const auto& edit : edits) {
            columns.emplace_back(read<i64>(edit["range"]["start"]["character"]));
        }
    }
    std::ranges::sort(columns);

    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "shutdown"}});
    DISCARD(UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr)));
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
    return columns;
}

} // namespace

TEST_CASE("ghoti lsp counts UTF-16 units by default and bytes when the client offers UTF-8") {
    CHECK(rename_emoji_columns(lsp::json::object()) == std::vector<i64>{6, 14, 22});
    const lsp::json utf8{
        {"general", {{"positionEncodings", lsp::json::array({"utf-8", "utf-16"})}}}};
    CHECK(rename_emoji_columns(utf8) == std::vector<i64>{6, 14, 24});
}

namespace {

// An initialized child server that debounces edits by `debounce_ms`
auto start_server(std::string_view debounce_ms) -> stdx::box<piped_process> {
    auto proc{stdx::make_box<piped_process>(lsp_argv(std::string{debounce_ms}))};
    REQUIRE(proc->is_running());

    lsp::write_message(proc->stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", 1},
                           {"method", "initialize"},
                           {
                               "params",
                               {
                                   {"initializationOptions", {{"analysisTimeoutSeconds", 0}}},
                                   {"capabilities", lsp::json::object()},
                               },
                           },
                       });
    CHECK(lsp::read_message(proc->stdout_stream(), std::cerr));
    lsp::write_message(proc->stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "initialized"},
                           {"params", lsp::json::object()},
                       });
    return proc;
}

auto open_document(piped_process& proc, std::string_view uri, std::string_view text) -> void {
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didOpen"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"languageId", "ghoti"},
                                           {"version", 1},
                                           {"text", text},
                                       },
                                   },
                               },
                           },
                       });
}

// `start_server` with `uri` opened as `text`, its first diagnostics already read
auto start_with_document(std::string_view debounce_ms, std::string_view uri, std::string_view text)
    -> stdx::box<piped_process> {
    auto proc{start_server(debounce_ms)};
    open_document(*proc, uri, text);
    const auto opened = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
    CHECK(opened["method"] == "textDocument/publishDiagnostics");
    return proc;
}

auto request_hover(piped_process& proc, i32 id, std::string_view uri, i32 line, i32 character)
    -> void {
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"id", id},
                           {"method", "textDocument/hover"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                       },
                                   },
                                   {
                                       "position",
                                       {
                                           {"line", line},
                                           {"character", character},
                                       },
                                   },
                               },
                           },
                       });
}

auto replace_all(piped_process& proc, std::string_view uri, i32 version, std::string_view text)
    -> void {
    lsp::write_message(proc.stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "textDocument/didChange"},
                           {
                               "params",
                               {
                                   {
                                       "textDocument",
                                       {
                                           {"uri", uri},
                                           {"version", version},
                                       },
                                   },
                                   {
                                       "contentChanges",
                                       lsp::json::array({
                                           {
                                               {"text", text},
                                           },
                                       }),
                                   },
                               },
                           },
                       });
}

auto shut_down(piped_process& proc) -> void {
    lsp::write_message(proc.stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "shutdown"}});

    // Diagnostics still being published come first, and must be drained so the server can exit
    auto shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    while (!shutdown_resp.contains("id")) {
        shutdown_resp = UNWRAP(lsp::read_message(proc.stdout_stream(), std::cerr));
    }
    CHECK(shutdown_resp["id"] == 99);
    lsp::write_message(proc.stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);
}

} // namespace

TEST_CASE("ghoti lsp publishes a debounced edit's diagnostics with no request after it") {
    constexpr std::string_view uri{"file:///test_e2e_debounced.gh"};
    auto                       proc{start_with_document("50", uri, "pub const x = 5;\n")};

    // Nothing follows the edit, so only the debounce timer can publish its diagnostics
    replace_all(*proc, uri, 2, "pub const x: i32 = true;\n");
    const auto published = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
    CHECK(published["method"] == "textDocument/publishDiagnostics");
    CHECK(published["params"]["diagnostics"].size() == 1);

    shut_down(*proc);
}

TEST_CASE("ghoti lsp answers a query right after an edit without waiting out the debounce") {
    constexpr std::string_view uri{"file:///test_e2e_parked.gh"};
    auto                       proc{start_server("600000")};

    // The hover needs the opened text analyzed, which starts at once instead of in ten minutes
    open_document(*proc, uri, "pub const x = 5;\npub const y = x + 1;\n");
    request_hover(*proc, 2, uri, 1, 14);

    // The analysis's diagnostics come before the answer that waited on it
    const auto published = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
    CHECK(published["method"] == "textDocument/publishDiagnostics");
    const auto hover = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
    CHECK(hover["id"] == 2);
    CHECK(read<std::string>(hover["result"]["contents"]["value"]).contains(": comptime_int = 5"));

    shut_down(*proc);
}

TEST_CASE("ghoti lsp answers a request it was asked to cancel exactly once") {
    constexpr std::string_view uri{"file:///test_e2e_cancel.gh"};
    auto                       proc{start_with_document("0", uri, "pub const x = 5;\n")};

    replace_all(*proc, uri, 2, "pub const x = 6;\n");
    request_hover(*proc, 7, uri, 0, 10);
    lsp::write_message(proc->stdin_stream(),
                       {
                           {"jsonrpc", "2.0"},
                           {"method", "$/cancelRequest"},
                           {"params", {{"id", 7}}},
                       });

    // Cancelled, or answered if the cancellation came too late; either way only once
    usize answers{0};
    lsp::write_message(proc->stdin_stream(),
                       {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "shutdown"}});
    while (true) {
        const auto message = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
        if (!message.contains("id")) { continue; }
        if (message["id"] == 99) { break; }
        CHECK(message["id"] == 7);
        if (message.contains("error")) {
            CHECK(message["error"]["code"] == lsp::error_code::REQUEST_CANCELLED);
        }
        ++answers;
    }
    CHECK(answers == 1);

    lsp::write_message(proc->stdin_stream(), {{"jsonrpc", "2.0"}, {"method", "exit"}});
    CHECK(UNWRAP(proc->close_stdin_and_wait()) == 0);
}

TEST_CASE("ghoti lsp answers completion with a flat list of items") {
    constexpr std::string_view uri{"file:///test_e2e_completion.gh"};
    auto                       proc{start_with_document("0", uri, R"(const Shape = interface {
    pub const area = fn(&self): i32;
};
const total = fn(s: &impl Shape): i32 {
    return s.area();
};
)")};

    const auto complete_at{[&](i32 id, i32 line, i32 character) -> lsp::json {
        lsp::write_message(proc->stdin_stream(),
                           {
                               {"jsonrpc", "2.0"},
                               {"id", id},
                               {"method", "textDocument/completion"},
                               {
                                   "params",
                                   {
                                       {"textDocument", {{"uri", uri}}},
                                       {"position", {{"line", line}, {"character", character}}},
                                   },
                               },
                           });
        auto response = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
        while (!response.contains("id")) {
            response = UNWRAP(lsp::read_message(proc->stdout_stream(), std::cerr));
        }
        CHECK(response["id"] == id);
        return lsp::json{response["result"]["items"]};
    }};
    const auto labels_of{[](lsp::json_view items) {
        std::vector<std::string> labels;
        for (const auto& item : items) {
            REQUIRE(item.is_object());
            labels.emplace_back(read<std::string>(item["label"]));
        }
        return labels;
    }};

    // No bounded receiver, so the general list answers
    const auto general = complete_at(2, 4, 4);
    REQUIRE(general.is_array());
    const auto general_labels{labels_of(general)};
    CHECK(std::ranges::contains(general_labels, "total"));
    CHECK(std::ranges::contains(general_labels, "return"));

    // After `s.`, the members its `impl Shape` bound provides
    const auto members = complete_at(3, 4, 13);
    REQUIRE(members.is_array());
    CHECK(labels_of(members) == std::vector<std::string>{"area"});

    shut_down(*proc);
}

TEST_CASE("ghoti lsp analyzes code reading a missing import without verifying its GIR (#647)") {
    // The missing `ryu` poisons the generic instance silently, since its load error was reported
    constexpr std::string_view uri{"file:///test_e2e_missing_import.gh"};
    auto                       proc{start_with_document("0", uri, R"(import std;
import ryu;
const Result = std.Result;
const Error = std.fmt.Error;
const DecimalInt = FloatDecimal = ryu.to_decimal;
const Mode = enum { scientific, decimal };
const Options = struct {
    mode: Mode = scientific,
    precision: (usize) = empty};
const render = fn(buf: []u8, value: auto, options: Options): Result([]u8, Error) {
    const T = (@TypeOf(value));
    const Wide = DecimalInt()((T));
    return match (options.mode) {
        .scientific => (Wide),
        .decimal => 0};
};
@[testing] const check = fn(comptime T: type, value: T, expected: []u8): void {
    let mut buf: [6000]u8 = undefined;
    match (render(buf[..], value, .{})) {
        .ok(|s|) => @expect(std.mem.eql(u8, expected, s)),
        .err => @expect(false),
    }
};
test "render f32" {
    check(f32, 0, "0e0");
}
)")};
    shut_down(*proc);
}

} // namespace ghoti::tests
