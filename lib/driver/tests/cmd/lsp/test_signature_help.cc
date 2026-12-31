#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/signature_help.hh"
#include "helpers/json_read.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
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
    CHECK(active_parameter(pointer) == "alignment: Option(usize) = .none");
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
                              "    return if (std.mem.eql(\"a\", \n",
                              {2, 31});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(help["signatures"][0]["label"] == "eql(a: []auto, b: []std.meta.Elem(@TypeOf(a))): bool");
    CHECK(active_parameter(help) == "b: []std.meta.Elem(@TypeOf(a))");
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

TEST_CASE("signature help on a method leaves out the `self` its receiver passes") {
    constexpr std::string_view point{
        "const Point = struct {\n"
        "    x: i32,\n"
        "    pub const dist = fn(&self, other: Point, scale: i32): i32 {\n"
        "        return self.x - other.x + scale;\n"
        "    };\n"
        "    pub const new = fn(x: i32): Point { return .{ .x = x }; };\n"
        "};\n"};
    const auto method =
        help_at(std::string{point} + "pub const main = fn(): i32 { let p = "
                                     "Point.new(1); return p.dist(Point.new(2), 3); };\n",
                {7, 79});
    INFO(method.dump());
    REQUIRE(method.is_object());
    CHECK(method["signatures"][0]["label"] == "dist(other: Point, scale: i32): i32");
    CHECK(active_parameter(method) == "scale: i32");

    // Through the type, a static method keeps every parameter
    const auto made =
        help_at(std::string{point} + "pub const main = fn(): i32 { let p = "
                                     "Point.new(1); return p.dist(Point.new(2), 3); };\n",
                {7, 47});
    REQUIRE(made.is_object());
    CHECK(made["signatures"][0]["label"] == "new(x: i32): Point");

    // An implicit call names the member of the expected type
    const auto implicit =
        help_at(std::string{point} + "pub const main = fn(): i32 { let p: Point = "
                                     ".new(4); return p.x; };\n",
                {7, 49});
    INFO(implicit.dump());
    REQUIRE(implicit.is_object());
    CHECK(implicit["signatures"][0]["label"] == "new(x: i32): Point");
}

TEST_CASE("signature help skips the brackets and commas in a string") {
    const auto context{lsp::call_context_at("f(\")\", \"(,\", ", {0, 13})};
    REQUIRE(context);
    CHECK(context->callee == "f");
    CHECK(context->active_parameter == 2);

    const auto help = help_at("const add = fn(a: []u8, b: i32): i32 { return b; };\n"
                              "pub const main = fn(): i32 { return add(\")\", 2); };\n",
                              {1, 45});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(active_parameter(help) == "b: i32");
}

TEST_CASE("signature help reads a closure's type, and a parameter's doc") {
    const auto closure = help_at("pub const main = fn(): i32 { let clo = fn(n: i32, m: i32): i32 { "
                                 "return n + m; }; return clo(1, 2); };\n",
                                 {0, 96});
    INFO(closure.dump());
    REQUIRE(closure.is_object());
    CHECK(active_parameter(closure) == "m: i32");

    const auto documented = help_at("const go = fn(\n"
                                    "    /// How far to go\n"
                                    "    by: i32,\n"
                                    "): i32 { return by; };\n"
                                    "pub const main = fn(): i32 { return go(2); };\n",
                                    {4, 39});
    INFO(documented.dump());
    REQUIRE(documented.is_object());
    CHECK(documented["signatures"][0]["parameters"][0]["documentation"]["value"] ==
          "How far to go");
}

TEST_CASE("signature help on an impl method offers the interface's signature too") {
    const auto help = help_at(
        "const Scale = interface { pub const scaled = fn(&self, by: i32): i32; };\n"
        "const Box = struct { w: i32 };\n"
        "impl Scale for Box { pub const scaled = fn(&self, factor: i32): i32 { return self.w * "
        "factor; }; }\n"
        "pub const main = fn(): i32 { let b = Box{ .w = 2 }; return b.scaled(3); };\n",
        {3, 68});
    INFO(help.dump());
    REQUIRE(help.is_object());
    REQUIRE(help["signatures"].size() == 2);
    CHECK(help["signatures"][0]["label"] == "scaled(factor: i32): i32");
    CHECK(help["signatures"][1]["label"] == "scaled(by: i32): i32");
}

TEST_CASE("signature help inside a struct initializer lists its fields") {
    const std::string_view source{"const Point = struct {\n"
                                  "    x: i32,\n"
                                  "    /// Up\n"
                                  "    y: i32 = 0,\n"
                                  "};\n"
                                  "pub const main = fn(): i32 { let p = Point{ .x = 1, .y = 2 }; "
                                  "return p.x; };\n"};
    const auto             help = help_at(source, {5, 57});
    INFO(help.dump());
    REQUIRE(help.is_object());
    CHECK(help["signatures"][0]["label"] == "Point{ x: i32, y: i32 = 0 }");
    CHECK(active_parameter(help) == "y: i32 = 0");
    CHECK(help["signatures"][0]["parameters"][1]["documentation"]["value"] == "Up");

    const auto context{lsp::initializer_context_at("let p = Point{ .x = 1, .", {0, 24})};
    REQUIRE(context);
    CHECK(context->written.size() == 1);
    CHECK_FALSE(lsp::initializer_context_at("const f = fn(): Box {", {0, 21}));
    CHECK_FALSE(lsp::initializer_context_at("if (a) { b = 1; ", {0, 16}));
}

TEST_CASE(
    "signature help inside an anonymous initializer lists the fields of the type it's given") {
    const std::string_view source{
        "const Point = struct { x: i32, y: i32 = 0 };\n"
        "const draw = fn(p: Point): i32 { return p.x; };\n"
        "pub const main = fn(): i32 { let q: Point = .{ .x = 1, .y = 2 }; return draw(.{ .x = 3, "
        ".y = 4 }) + q.x; };\n"};

    // An annotation names the type, and so does the parameter an argument fills
    const auto declared = help_at(source, {2, 60});
    INFO(declared.dump());
    REQUIRE(declared.is_object());
    CHECK(declared["signatures"][0]["label"] == "Point{ x: i32, y: i32 = 0 }");
    CHECK(active_parameter(declared) == "y: i32 = 0");

    const auto argument = help_at(source, {2, 93});
    INFO(argument.dump());
    REQUIRE(argument.is_object());
    CHECK(argument["signatures"][0]["label"] == "Point{ x: i32, y: i32 = 0 }");
    CHECK(active_parameter(argument) == "y: i32 = 0");

    const auto context{lsp::initializer_context_at("let p: Point = .{ .x = 1, .", {0, 27})};
    REQUIRE(context);
    CHECK(context->anonymous);
    CHECK(context->type_at);
    // A positional `.{ a, b }` isn't a struct's initializer
    CHECK_FALSE(lsp::initializer_context_at("let a = .{ 1, ", {0, 14}));
}

TEST_CASE("signature help on a generic impl's method shows it as written and as instantiated") {
    const auto help =
        help_at("const Ext = fn(comptime T: type): type {\n"
                "    return interface {\n"
                "        /// Twice the value.\n"
                "        pub const twice = fn(self, b: T): T;\n"
                "    };\n"
                "};\n"
                "impl(T: type) Ext(T) for T where (@typeInfo(@TypeOf(T)) == .int) {\n"
                "    pub const twice = fn(self, b: T): T { return self + self + b; };\n"
                "}\n"
                "pub const main = fn(): i32 { let x: i32 = 3; return x.twice(1); };\n",
                {9, 60});
    INFO(help.dump());
    REQUIRE(help.is_object());
    REQUIRE(help["signatures"].size() == 2);
    CHECK(help["signatures"][0]["label"] == "twice(b: T): T");
    CHECK(help["signatures"][1]["label"] == "twice(b: i32): i32");
}

TEST_CASE("signature help is null outside a call") {
    CHECK(help_at("pub const main = fn(): i32 { return 0; };\n", {0, 36}).is_null());
}

TEST_CASE("signature help shows a typed pack and keeps it active for every argument after it") {
    const auto help = help_at("const sum = fn(scale: i64, r: i64...): i64 { return scale; };\n"
                              "pub const main = fn(): i32 {\n"
                              "    return @intCast(sum(2, 1, 2, 3));\n"
                              "};\n",
                              {2, 31});
    REQUIRE_FALSE(help.is_null());
    const auto& sig{help["signatures"][0]};
    INFO(sig.dump());
    CHECK(read<std::string>(sig["label"]).contains("r: i64..."));
    CHECK(active_parameter(help) == "r: i64...");
}

TEST_CASE("signature help counts the arguments a call left out (#1729)") {
    const auto help =
        help_at("const E = enum { bad };\n"
                "const parse = fn(comptime T: type, s: []u8, base: u8): builtin.Result(T, E) {\n"
                "    return .ok(@intCast(s.len * base));\n"
                "};\n"
                "pub const main = fn(): i32 {\n"
                "    let n: u8 = parse(\"a\", 16)!;\n"
                "    return n;\n"
                "};\n",
                {5, 27});
    REQUIRE_FALSE(help.is_null());
    CHECK(active_parameter(help) == "base: u8");
}

TEST_CASE(
    "signature help shows leading defaults, and counts around those a call left out (#1825)") {
    const std::string_view source{
        "const scaled = fn(comptime T: type, comptime BASE: i32 = 10, value: i32): T {\n"
        "    return @intCast(value * BASE);\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let a = scaled(i32, 4);\n"
        "    let b: i32 = scaled(4);\n"
        "    return a + b;\n"
        "};\n"};
    CHECK(active_parameter(help_at(source, {4, 19})) == "comptime T: type");
    CHECK(active_parameter(help_at(source, {4, 24})) == "value: i32");
    CHECK(active_parameter(help_at(source, {5, 24})) == "value: i32");
    const auto help = help_at(source, {4, 24});
    CHECK(read<std::string>(help["signatures"][0]["label"]).contains("comptime BASE: i32 = 10"));
}

TEST_CASE("signature help places what a method left out after its receiver") {
    const std::string_view source{
        "const Pool = struct {\n"
        "    v: i32,\n"
        "    pub const take = fn(&self, comptime Item: type, more: i32): Item {\n"
        "        return @intCast(self.v + more);\n"
        "    };\n"
        "    pub const make = fn(comptime R: type, v: i32): R { return .{ .v = v }; };\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let p: Pool = .make(3);\n"
        "    let n: i32 = Pool.take(&p, 4);\n"
        "    return n + p.v;\n"
        "};\n"};
    CHECK(active_parameter(help_at(source, {8, 24})) == "v: i32");
    CHECK(active_parameter(help_at(source, {9, 28})) == "&self");
    CHECK(active_parameter(help_at(source, {9, 32})) == "more: i32");
}

TEST_CASE("signature help counts a partly written prefix, with its receiver written or not") {
    const std::string_view source{"const Pool = struct {\n"
                                  "    n: i32,\n"
                                  "    pub const take = fn(&self, comptime Out: type, comptime "
                                  "BASE: i32 = 10, value: i32): Out "
                                  "{\n"
                                  "        return @intCast(self.n * value * BASE);\n"
                                  "    };\n"
                                  "};\n"
                                  "pub const main = fn(): i32 {\n"
                                  "    let p: Pool = .{ .n = 2 };\n"
                                  "    let a = Pool.take(&p, i32, 4);\n"
                                  "    let b = p.take(i32, 4);\n"
                                  "    return a + b;\n"
                                  "};\n"};
    CHECK(active_parameter(help_at(source, {8, 23})) == "&self");
    CHECK(active_parameter(help_at(source, {8, 27})) == "comptime Out: type");
    CHECK(active_parameter(help_at(source, {8, 32})) == "value: i32");
    CHECK(active_parameter(help_at(source, {9, 20})) == "comptime Out: type");
    CHECK(active_parameter(help_at(source, {9, 25})) == "value: i32");
}

TEST_CASE("signature help isn't led to a receiver by a default that ends like one") {
    const std::string_view source{
        "const Myself = i32;\n"
        "const f = fn(comptime T: type = Myself, comptime BASE: i32 = 10, value: i32): T {\n"
        "    return @intCast(value * BASE);\n"
        "};\n"
        "pub const main = fn(): i32 { return f(i32, 4); };\n"};
    CHECK(active_parameter(help_at(source, {4, 43})) == "value: i32");
}

} // namespace ghoti::tests
