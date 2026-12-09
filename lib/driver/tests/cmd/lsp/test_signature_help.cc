#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/signature_help.hh"
#include "helpers/json_read.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The signature help at `target` in `source`
[[nodiscard]] auto help_at(std::string_view source, source_location target) -> lsp::json {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_signature_help.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    return lsp::signature_help(
        session->get_manager(), session->get_ctx().user_type_names, *module, target);
}

// The label of the parameter the help marks active
[[nodiscard]] auto active_parameter(lsp::json_view help) -> std::string {
    const auto& sig{help["signatures"][0]};
    const auto& range{sig["parameters"][read<usize>(help["activeParameter"])]["label"]};
    const auto  label{read<std::string>(sig["label"])};
    return label.substr(read<usize>(range[0]), read<usize>(range[1]) - read<usize>(range[0]));
}

} // namespace

TEST_CASE("call_context_at finds the open call and the argument the cursor is on") {
    const auto context{lsp::call_context_at("let x = f(a, g(b), ", {0, 19})};
    REQUIRE(context);
    CHECK(context->callee == "f");
    CHECK(context->active_parameter == 2);

    const auto nested{lsp::call_context_at("std.mem.eql(u8, g(b, ", {0, 21})};
    REQUIRE(nested);
    CHECK(nested->callee == "g");
    CHECK(nested->active_parameter == 1);

    CHECK_FALSE(lsp::call_context_at("if (a, ", {0, 7}));
    CHECK_FALSE(lsp::call_context_at("let s = .{ a, ", {0, 14}));
    CHECK_FALSE(lsp::call_context_at("f(a); b", {0, 7}));
}

TEST_CASE("signature help on a builtin reads the builtin table") {
    const auto context{lsp::call_context_at("let x = @intCast(u8, ", {0, 21})};
    REQUIRE(context);
    CHECK(context->callee == "@intCast");

    const auto help = help_at("pub const main = fn(): i32 {\n"
                              "    let big: i64 = 7;\n"
                              "    return @intCast(i32, big);\n"
                              "};\n",
                              {2, 25});
    REQUIRE_FALSE(help.is_null());
    const auto& sig{help["signatures"][0]};
    CHECK(read<std::string>(sig["label"]) == "@intCast(comptime T: type, expression: auto): T");
    CHECK(active_parameter(help) == "expression: auto");
    CHECK(read<std::string>(sig["documentation"]["value"]).contains("keeping its value"));

    // A default holding a call and a variadic tail each stay one parameter
    const auto pointer = help_at("const P = @Pointer(u8, true, false, );\n", {0, 35});
    REQUIRE_FALSE(pointer.is_null());
    CHECK(active_parameter(pointer) == "alignment: Option(usize) = .empty");
    const auto call = help_at("const f = fn(a: i32, b: i32): i32 { return a + b; };\n"
                              "const r = @call(.auto, f, 1, 2);\n",
                              {1, 30});
    REQUIRE_FALSE(call.is_null());
    CHECK(active_parameter(call) == "args: auto...");
}

TEST_CASE("signature help shows a generic function as written, marking the argument") {
    const auto help = help_at("/// The larger of two values\n"
                              "const pick = fn(comptime T: type, a: T, b: T = a): T where T: "
                              "builtin.Comparable {\n"
                              "    return if (a < b) b else a;\n"
                              "};\n"
                              "pub const main = fn(): i32 { return pick(i32, 1, \n",
                              {4, 49});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(help["signatures"][0]["label"] == "pick(comptime T: type, a: T, b: T = a): T");
    CHECK(active_parameter(help) == "b: T = a");
    CHECK(help["signatures"][0]["documentation"]["value"] == "The larger of two values");
}

TEST_CASE("signature help follows a path through std") {
    const auto help = help_at("import std;\n"
                              "pub const main = fn(): i32 {\n"
                              "    return if (std.mem.eql(u8, \"a\", \n",
                              {2, 35});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(help["signatures"][0]["label"] == "eql(comptime T: type, a: []T, b: []T): bool");
    CHECK(active_parameter(help) == "b: []T");
}

TEST_CASE("signature help reads an analyzed callable's type when the path names no declaration") {
    const auto help = help_at("const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                              "pub const main = fn(): i32 {\n"
                              "    let f = add;\n"
                              "    return f(1, 2);\n"
                              "};\n",
                              {3, 16});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(read<std::string>(help["signatures"][0]["label"]).contains("i32"));
    CHECK(help["activeParameter"] == 1);
}

TEST_CASE("signature help is null outside a call") {
    CHECK(help_at("pub const main = fn(): i32 { return 0; };\n", {0, 36}).is_null());
}

} // namespace ghoti::tests
