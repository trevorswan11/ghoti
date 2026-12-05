#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/member_completion.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/session.hh"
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

} // namespace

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

} // namespace ghoti::tests
