#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/member_completion.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The member completions at `target` in `source`
[[nodiscard]] auto members_at(std::string_view source, source_location target) -> lsp::json {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_member_completion.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    return lsp::bound_member_completions(session->get_manager(), *module, target);
}

// A program whose `main` ends in the unfinished statement `typed`, and the members offered there
[[nodiscard]] auto typed_in_main(std::string_view typed, bool implicit = false) -> lsp::json {
    constexpr std::string_view util{
        "pub const Point = struct {\n"
        "    pub x: i32,\n"
        "    pub y: i32,\n"
        "    hidden: i32,\n"
        "    pub const dist = fn(self): i32 { return self.x + self.y; };\n"
        "    const secret = fn(self): i32 { return self.hidden; };\n"
        "    pub const zero = fn(): Point { return .{ .x = 0, .y = 0, .hidden = 0 }; };\n"
        "};\n"
        "pub const Shade = enum { dark, light };\n"
        "pub const LIMIT = 10;\n"
        "pub const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
        "const internal = 3;\n"};
    constexpr std::string_view head{
        "import \"util.gh\" as util;\n"
        "const Shape = interface {\n"
        "    const area = fn(self): i32;\n"
        "    const doubled = fn(self): i32 { return self.area() * 2; };\n"
        "};\n"
        "const Box = struct {\n"
        "    w: i32,\n"
        "    h: i32,\n"
        "    const scaled = fn(self, by: i32): Box { return .{ .w = self.w * by, .h = self.h }; "
        "};\n"
        "    const new = fn(): Box { return .{ .w = 1, .h = 2 }; };\n"
        "};\n"
        "impl Shape for Box {\n"
        "    const area = fn(self): i32 { return self.w * self.h; };\n"
        "}\n"
        "const Pair = fn(comptime T: type): type {\n"
        "    return struct {\n"
        "        first: T,\n"
        "        second: T,\n"
        "        const sum = fn(self): T { return self.first + self.second; };\n"
        "    };\n"
        "};\n"
        "const Color = enum {\n"
        "    red,\n"
        "    green,\n"
        "    const is_red = fn(self): bool { return self == .red; };\n"
        "};\n"
        "const paint = fn(c: Color, strength: i32): i32 { return strength; };\n"
        "const Handle = opaque {\n"
        "    const fd = fn(&self): i32 { return 3; };\n"
        "    const fresh = fn(): i32 { return 0; };\n"
        "};\n"
        "const Event = extern struct {\n"
        "    kind: c_int,\n"
        "    @[flatten] body: extern union { key: u32, wheel: i16 },\n"
        "};\n"
        "impl Shape for Handle {\n"
        "    const area = fn(self): i32 { return 1; };\n"
        "}\n"
        "pub const main = fn(): i32 {\n"
        "    let b = Box.new();\n"
        "    let p = util.Point.zero();\n"
        "    let pr = Pair(i32){ .first = 1, .second = 2 };\n"
        "    let xs = [3]i32{ 1, 2, 3 };\n"
        "    let sl: []i32 = &xs;\n"
        "    let rb = &b;\n"
        "    let c = Color.green;\n"
        "    let tup = .{ 1, true, b };\n"
        "    let rtup = &tup;\n"
        "    let nest: struct { struct { u8, f64 }, Color } = .{ .{ 1, 2.5 }, .red };\n"
        "    let anon = .{ .count = 1, .on = true, .box = b };\n"
        "    let hd: ^mut Handle = nullptr;\n"
        "    let ev: Event = undefined;\n"};
    constexpr std::string_view tail{"\n    return 0;\n};\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_receiver_members.gh"};
    CHECK(loader.add("util.gh", std::string{util}));
    CHECK(loader.add(path, fmt::format("{}    {}{}", head, typed, tail)));

    auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                module{UNWRAP(session->analyze(path))};
    const auto                line{static_cast<usize>(std::ranges::count(head, '\n'))};
    const lsp::relation_index relations{session->get_manager()};
    const auto                context{
        lsp::completion_context_at(std::string_view{module->source}, {line, 4 + typed.size()})};
    const auto& names{session->get_ctx().user_type_names};
    if (implicit) {
        return lsp::implicit_member_completions(
            session->get_manager(), relations, names, *module, context);
    }
    return lsp::receiver_member_completions(session->get_manager(),
                                            relations,
                                            names,
                                            *module,
                                            context,
                                            session->get_ctx().applied_impls);
}

} // namespace

TEST_CASE("a struct value offers its fields, its methods and its impl blocks' methods") {
    const auto items = typed_in_main("b.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "w"));
    CHECK(lsp::has_field(items, "label", "h"));
    CHECK(lsp::has_field(items, "label", "scaled"));
    CHECK(lsp::has_field(items, "label", "area"));
    CHECK(lsp::has_field(items, "label", "doubled"));
    CHECK(lsp::has_field(items, "detail", "i32"));
    CHECK(lsp::has_field(items, "detail", "fn(self, by: i32): Box"));
    // A function that takes no `self` is the type's, not a value's
    CHECK_FALSE(lsp::has_field(items, "label", "new"));
    CHECK_FALSE(lsp::has_field(items, "label", "const"));
    CHECK(items.size() == 5);

    // With part of the member typed, and through a reference
    CHECK(lsp::has_field(typed_in_main("b.sc"), "label", "scaled"));
    CHECK(lsp::has_field(typed_in_main("rb."), "label", "w"));
}

TEST_CASE("a pointer to an opaque type offers the type's methods and its impl blocks' methods") {
    const auto items = typed_in_main("hd.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "fd"));
    CHECK(lsp::has_field(items, "label", "area"));
    CHECK_FALSE(lsp::has_field(items, "label", "fresh"));
}

TEST_CASE("a value offers the fields its flattened fields bring in") {
    const auto items = typed_in_main("ev.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "kind"));
    CHECK(lsp::has_field(items, "label", "body"));
    CHECK(lsp::has_field(items, "label", "key"));
    CHECK(lsp::has_field(items, "label", "wheel"));
}

TEST_CASE("a value of another module's type offers only what is pub") {
    const auto items = typed_in_main("p.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "x"));
    CHECK(lsp::has_field(items, "label", "y"));
    CHECK(lsp::has_field(items, "label", "dist"));
    CHECK_FALSE(lsp::has_field(items, "label", "hidden"));
    CHECK_FALSE(lsp::has_field(items, "label", "secret"));
    CHECK_FALSE(lsp::has_field(items, "label", "zero"));
}

TEST_CASE("a call's result, a generic instance, an enum and a slice offer their members") {
    const auto chained = typed_in_main("util.Point.zero().");
    INFO(chained.dump());
    REQUIRE(chained.is_array());
    CHECK(lsp::has_field(chained, "label", "dist"));

    const auto pair = typed_in_main("pr.");
    INFO(pair.dump());
    REQUIRE(pair.is_array());
    CHECK(lsp::has_field(pair, "label", "first"));
    CHECK(lsp::has_field(pair, "label", "second"));
    CHECK(lsp::has_field(pair, "label", "sum"));

    const auto color = typed_in_main("c.");
    INFO(color.dump());
    REQUIRE(color.is_array());
    CHECK(lsp::has_field(color, "label", "is_red"));

    const auto slice = typed_in_main("sl.");
    INFO(slice.dump());
    REQUIRE(slice.is_array());
    CHECK(lsp::has_field(slice, "label", "len"));
    CHECK(lsp::has_field(slice, "label", "ptr"));
    CHECK(lsp::has_field(slice, "detail", "^i32"));
    CHECK(lsp::has_field(typed_in_main("xs."), "label", "len"));
}

TEST_CASE("a tuple offers its element indices and its length") {
    const auto items = typed_in_main("tup.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "0"));
    CHECK(lsp::has_field(items, "label", "1"));
    CHECK(lsp::has_field(items, "label", "2"));
    CHECK(lsp::has_field(items, "label", "len"));
    CHECK(lsp::has_field(items, "detail", "i32"));
    CHECK(lsp::has_field(items, "detail", "bool"));
    CHECK(lsp::has_field(items, "detail", "Box"));
    CHECK(lsp::has_field(items, "detail", "usize"));
    CHECK(items.size() == 4);

    // Through a reference, and into an element that is a tuple or a struct
    CHECK(lsp::has_field(typed_in_main("rtup."), "label", "2"));
    const auto inner = typed_in_main("nest.0.");
    INFO(inner.dump());
    CHECK(lsp::has_field(inner, "label", "1"));
    CHECK(lsp::has_field(inner, "detail", "f64"));
    CHECK(lsp::has_field(typed_in_main("tup.2."), "label", "scaled"));
    CHECK(lsp::has_field(typed_in_main("nest.1."), "label", "is_red"));

    // With an index partly typed the indices are still what's offered
    const auto typed = typed_in_main("tup.1");
    INFO(typed.dump());
    CHECK(lsp::has_field(typed, "label", "1"));
}

TEST_CASE("an anonymous struct offers the fields its literal named") {
    const auto items = typed_in_main("anon.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "count"));
    CHECK(lsp::has_field(items, "label", "on"));
    CHECK(lsp::has_field(items, "label", "box"));
    CHECK(lsp::has_field(items, "detail", "i32"));
    CHECK(lsp::has_field(items, "detail", "bool"));
    CHECK(lsp::has_field(items, "detail", "Box"));
    CHECK(items.size() == 3);
    CHECK(lsp::has_field(typed_in_main("anon.box."), "label", "scaled"));
}

TEST_CASE("a module's name offers its public declarations") {
    const auto items = typed_in_main("util.");
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "Point"));
    CHECK(lsp::has_field(items, "label", "Shade"));
    CHECK(lsp::has_field(items, "label", "add"));
    CHECK(lsp::has_field(items, "label", "LIMIT"));
    CHECK(lsp::has_field(items, "detail", "fn(a: i32, b: i32): i32"));
    CHECK_FALSE(lsp::has_field(items, "label", "internal"));
    CHECK(items.size() == 4);

    CHECK(lsp::has_field(typed_in_main("util.Po"), "label", "Point"));
}

TEST_CASE("std and a module it imports offer their public names") {
    const auto offered{[](std::string_view typed) {
        mod::overlay_loader         loader;
        const std::filesystem::path path{"test_std_members.gh"};
        const auto                  source{
            fmt::format("import std;\npub const main = fn(): i32 {{\n    {}\n}};\n", typed)};
        CHECK(loader.add(path, source));

        auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto                module{UNWRAP(session->analyze(path))};
        const lsp::relation_index relations{session->get_manager()};
        return lsp::receiver_member_completions(
            session->get_manager(),
            relations,
            session->get_ctx().user_type_names,
            *module,
            lsp::completion_context_at(std::string_view{module->source}, {2, 4 + typed.size()}));
    }};

    const auto top = offered("std.");
    REQUIRE(top.is_array());
    CHECK(lsp::has_field(top, "label", "mem"));
    CHECK(lsp::has_field(top, "label", "Option"));
    // An import std keeps to itself
    CHECK_FALSE(lsp::has_field(top, "label", "array_list"));

    const auto mem = offered("std.mem.");
    REQUIRE(mem.is_array());
    CHECK(lsp::has_field(mem, "label", "is_valid_align"));
}

TEST_CASE("a type's name offers its variants and everything its body and impl blocks declare") {
    const auto box = typed_in_main("Box.");
    INFO(box.dump());
    REQUIRE(box.is_array());
    CHECK(lsp::has_field(box, "label", "new"));
    CHECK(lsp::has_field(box, "label", "scaled"));
    CHECK(lsp::has_field(box, "label", "area"));
    CHECK_FALSE(lsp::has_field(box, "label", "w"));

    // Through a module, where only what is pub can be named
    const auto point = typed_in_main("util.Point.");
    INFO(point.dump());
    REQUIRE(point.is_array());
    CHECK(lsp::has_field(point, "label", "zero"));
    CHECK(lsp::has_field(point, "label", "dist"));
    CHECK_FALSE(lsp::has_field(point, "label", "secret"));

    const auto shade = typed_in_main("util.Shade.");
    INFO(shade.dump());
    REQUIRE(shade.is_array());
    CHECK(lsp::has_field(shade, "label", "dark"));
    CHECK(lsp::has_field(shade, "label", "light"));

    const auto color = typed_in_main("Color.");
    INFO(color.dump());
    REQUIRE(color.is_array());
    CHECK(lsp::has_field(color, "label", "red"));
    CHECK(lsp::has_field(color, "label", "green"));
    CHECK(lsp::has_field(color, "label", "is_red"));
}

TEST_CASE("a bare dot offers the variants and static members of the type expected there") {
    // A declaration's annotation, with nothing and with part of the name written
    const auto annotated = typed_in_main("let cc: Color = .", true);
    INFO(annotated.dump());
    REQUIRE(annotated.is_array());
    CHECK(lsp::has_field(annotated, "label", "red"));
    CHECK(lsp::has_field(annotated, "label", "green"));
    CHECK_FALSE(lsp::has_field(annotated, "label", "is_red"));
    CHECK(annotated.size() == 2);
    CHECK(lsp::has_field(typed_in_main("let cc: util.Shade = .da", true), "label", "dark"));

    // A struct's functions that take no `self` build one
    const auto built = typed_in_main("let bb: Box = .", true);
    INFO(built.dump());
    REQUIRE(built.is_array());
    CHECK(lsp::has_field(built, "label", "new"));
    CHECK_FALSE(lsp::has_field(built, "label", "scaled"));
    CHECK_FALSE(lsp::has_field(built, "label", "area"));
    CHECK_FALSE(lsp::has_field(built, "label", "w"));

    // An argument, an assignment and a comparison
    const auto argument = typed_in_main("let n = paint(.", true);
    INFO(argument.dump());
    REQUIRE(argument.is_array());
    CHECK(lsp::has_field(argument, "label", "red"));

    const auto assigned = typed_in_main("let mut m = Color.red; m = .", true);
    INFO(assigned.dump());
    REQUIRE(assigned.is_array());
    CHECK(lsp::has_field(assigned, "label", "green"));

    const auto compared = typed_in_main("let same = c == .", true);
    INFO(compared.dump());
    REQUIRE(compared.is_array());
    CHECK(lsp::has_field(compared, "label", "green"));
}

TEST_CASE("an initializer's entry offers the fields not yet written") {
    const auto fields_at{[](std::string_view line) {
        mod::overlay_loader         loader;
        const std::filesystem::path path{"test_field_names.gh"};
        CHECK(loader.add("shapes.gh",
                         "pub const Point = struct {\n"
                         "    pub x: i32,\n"
                         "    pub y: i32,\n"
                         "    hidden: i32 = 0,\n"
                         "};\n"));
        CHECK(loader.add(path,
                         fmt::format("import \"shapes.gh\" as shapes;\n"
                                     "const Box = struct {{ w: i32, h: i32, tag: [:0]u8 }};\n"
                                     "pub const main = fn(): i32 {{\n"
                                     "    {}\n"
                                     "    return 0;\n"
                                     "}};\n",
                                     line)));

        auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
        const auto module{UNWRAP(session->analyze(path))};
        return lsp::field_name_completions(
            session->get_manager(),
            *module,
            lsp::completion_context_at(std::string_view{module->source}, {3, 4 + line.size()}));
    }};

    const auto all = fields_at("let b = Box{ .");
    INFO(all.dump());
    REQUIRE(all.is_array());
    CHECK(all.size() == 3);
    CHECK(lsp::has_field(all, "label", "w"));
    CHECK(lsp::has_field(all, "detail", "[:0]u8"));

    const auto rest = fields_at("let b = Box{ .w = 1, .tag = \"a\", .");
    INFO(rest.dump());
    REQUIRE(rest.is_array());
    CHECK(rest.size() == 1);
    CHECK(lsp::has_field(rest, "label", "h"));

    // Another module's type, whose private field can't be written
    const auto foreign = fields_at("let p = shapes.Point{ .");
    INFO(foreign.dump());
    REQUIRE(foreign.is_array());
    CHECK(lsp::has_field(foreign, "label", "x"));
    CHECK_FALSE(lsp::has_field(foreign, "label", "hidden"));
}

TEST_CASE("self inside a method offers the type's own members") {
    constexpr std::string_view  source{"const Box = struct {\n"
                                       "    w: i32,\n"
                                       "    const area = fn(self): i32 { return self.w; };\n"
                                       "    const twice = fn(self): i32 {\n"
                                       "        return self.\n"
                                       "    };\n"
                                       "};\n"};
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_self_members.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                module{UNWRAP(session->analyze(path))};
    const lsp::relation_index relations{session->get_manager()};
    const auto                items = lsp::receiver_member_completions(
        session->get_manager(),
        relations,
        session->get_ctx().user_type_names,
        *module,
        lsp::completion_context_at(std::string_view{module->source}, {4, 20}));
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "w"));
    CHECK(lsp::has_field(items, "label", "area"));
    CHECK(lsp::has_field(items, "label", "twice"));
}

TEST_CASE("an integer offers the methods of a blanket impl analysis applied to it") {
    constexpr std::string_view source{
        "const Ext = fn(comptime T: type): type {\n"
        "    return interface { pub const twice = fn(self, b: T): T; };\n"
        "};\n"
        "impl(T: type) Ext(T) for T where (@typeInfo(@TypeOf(T)) == .int) {\n"
        "    pub const twice = fn(self, b: T): T { return self + self + b; };\n"
        "}\n"
        "pub const main = fn(): i32 {\n"
        "    let x: i32 = 3;\n"
        "    _ = x.twice(1);\n"
        "    return x.\n"
        "};\n"};
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_blanket_members.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                module{UNWRAP(session->analyze(path))};
    const lsp::relation_index relations{session->get_manager()};
    const auto                items = lsp::receiver_member_completions(
        session->get_manager(),
        relations,
        session->get_ctx().user_type_names,
        *module,
        lsp::completion_context_at(std::string_view{module->source}, {9, 13}),
        session->get_ctx().applied_impls);
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "twice"));
}

TEST_CASE("a where bound offers its interface's methods and those it requires") {
    const auto items = members_at("const biggest = fn(comptime T: type, x: T, y: T): T where T: "
                                  "builtin.Comparable {\n"
                                  "    return x.\n"
                                  "};\n",
                                  {1, 13});
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "cmp"));
    CHECK(lsp::has_field(items, "label", "max"));
    CHECK(lsp::has_field(items, "label", "clamp"));
    CHECK(lsp::has_field(items, "label", "partial_cmp"));
    CHECK(lsp::has_field(items, "label", "eq"));
}

TEST_CASE("an impl bound offers its interface's methods") {
    const auto items = members_at("const Shown = interface { pub const show = fn(&self): i32; };\n"
                                  "const Named = interface : Shown { pub const name = fn(&self): "
                                  "i32; };\n"
                                  "const use = fn(w: impl Named): i32 {\n"
                                  "    return w.na\n"
                                  "};\n",
                                  {3, 15});
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "name"));
    CHECK(lsp::has_field(items, "label", "show"));
}

TEST_CASE("a bound reached through std's aliases offers its methods") {
    const auto items = members_at("import std;\n"
                                  "const lowest = fn(comptime T: type, x: T, y: T): T where T: "
                                  "std.cmp.Comparable {\n"
                                  "    return x.\n"
                                  "};\n",
                                  {2, 13});
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "min"));
}

TEST_CASE("a receiver without bounds leaves completion to the general list") {
    CHECK(members_at("const f = fn(x: i32): i32 {\n"
                     "    return x.\n"
                     "};\n",
                     {1, 13})
              .is_null());
}

TEST_CASE("a future offers `.await` among its members") {
    constexpr std::string_view  head{"const answer = async fn(): i32 { return 42; };\n"
                                     "pub const use = async fn(): i32 {\n"
                                     "    let mut f = answer();\n"};
    constexpr std::string_view  typed{"f."};
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_future_members.gh"};
    CHECK(loader.add(path,
                     fmt::format("{}    {}\n    return 0;\n}};\npub const main = fn(): void {{ "
                                 "_ = use(); }};\n",
                                 head,
                                 typed)));

    auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                module{UNWRAP(session->analyze(path))};
    const lsp::relation_index relations{session->get_manager()};
    const auto                context{
        lsp::completion_context_at(std::string_view{module->source}, {3, 4 + typed.size()})};
    const auto items = lsp::receiver_member_completions(session->get_manager(),
                                                        relations,
                                                        session->get_ctx().user_type_names,
                                                        *module,
                                                        context,
                                                        session->get_ctx().applied_impls);
    INFO(items.dump());
    REQUIRE(items.is_array());
    CHECK(lsp::has_field(items, "label", "await"));
    CHECK(lsp::has_field(items, "label", "poll"));
}

} // namespace ghoti::tests
