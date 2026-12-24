#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>

#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/symbol_record.hh"
#include "module/module.hh"
#include "module/overlay_loader.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SOURCE{
    "const Shape = interface { pub const area = fn(&self): i32; };\n"
    "const Box = struct { w: i32 };\n"
    "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
    "impl Box { pub const grow = fn(&mut self): void { self.w += 1; }; }\n"
    "const twice = fn(n: i32): i32 { return n * 2; };\n"
    "pub const main = fn(): i32 {\n"
    "    let mut b = Box{ .w = 1 };\n"
    "    b.grow();\n"
    "    let mut total = twice(b.w);\n"
    "    total = total + twice(1);\n"
    "    return total;\n"
    "};\n"
    "const again = twice(3);\n"};

// The name the path of a call's caller ends in
[[nodiscard]] auto caller_name(const lsp::call_site& call) -> std::string {
    if (!call.caller) { return "<none>"; }
    const auto& owner{*call.caller->owner};
    return std::string{owner.source_between(owner.ast.location_of(call.caller->name),
                                            owner.ast.end_location_of(call.caller->name))};
}

} // namespace

TEST_CASE("A name's use is a declaration, a read, a write, a call or a type") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_use_kinds.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const lsp::use_kinds kinds{*module};
    const auto           kind_at{
        [&](source_location at) { return kinds.of(UNWRAP(lsp::name_at(*module, at))); }};
    using enum lsp::use_kind;
    CHECK(kind_at({4, 6}) == DECLARATION);
    CHECK(kind_at({8, 12}) == DECLARATION);
    CHECK(kind_at({8, 20}) == CALL);
    CHECK(kind_at({7, 6}) == CALL);
    CHECK(kind_at({8, 28}) == READ);
    CHECK(kind_at({9, 4}) == WRITE);
    CHECK(kind_at({9, 12}) == READ);
    CHECK(kind_at({3, 55}) == WRITE);
    CHECK(kind_at({2, 15}) == TYPE);
}

TEST_CASE("A function's callers are the calls of it and the functions that hold them") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_callers.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));
    auto        session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto  module{UNWRAP(session->analyze(path))};
    const auto& manager{session->get_manager()};

    const lsp::reference_index references{manager};
    const auto                 twice{UNWRAP(lsp::symbol_at(manager, *module, {4, 6}))};
    const auto                 calls{lsp::callers_of(manager, references, twice)};
    REQUIRE(calls.size() == 3);
    // A call in a local's initializer is its function's, and one at the top level its constant's
    CHECK(calls[0].at.span.start == source_location{8, 20});
    CHECK(caller_name(calls[0]) == "main");
    CHECK(calls[1].at.span.start == source_location{9, 20});
    CHECK(caller_name(calls[1]) == "main");
    CHECK(calls[2].at.span.start == source_location{12, 14});
    CHECK(caller_name(calls[2]) == "again");
}

TEST_CASE("An impl block is found from the interface it implements and the type it's for") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_impl_blocks.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));
    auto        session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto  module{UNWRAP(session->analyze(path))};
    const auto& manager{session->get_manager()};

    const lsp::relation_index relations{manager};
    const auto                shape{UNWRAP(lsp::symbol_at(manager, *module, {0, 6}))};
    const auto                box{UNWRAP(lsp::symbol_at(manager, *module, {1, 6}))};
    CHECK(relations.impls_of(shape).size() == 1);
    // The block that implements `Shape`, and the one with no interface
    CHECK(relations.impls_for(box).size() == 2);
    CHECK(relations.impls_of(box).empty());

    const auto targets{relations.implementations_of(shape)};
    REQUIRE(targets.size() == 1);
    CHECK(targets.front().span.start == source_location{2, 15});

    // The interface's `area` is implemented by the block's, which implements it back
    const auto required{UNWRAP(lsp::symbol_at(manager, *module, {0, 36}))};
    const auto given{relations.implementations_of(required)};
    REQUIRE(given.size() == 1);
    CHECK(given.front().span.start == source_location{2, 31});
    const auto written{UNWRAP(lsp::symbol_at(manager, *module, {2, 31}))};
    CHECK(UNWRAP(lsp::interface_member_of(manager, written)) == required);
    // A member of a block with no interface implements nothing
    const auto grow{UNWRAP(lsp::symbol_at(manager, *module, {3, 21}))};
    CHECK_FALSE(lsp::interface_member_of(manager, grow));
}

TEST_CASE("A negative impl is no implementation of its interface or for its target") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_negative_impl_blocks.gh"};
    CHECK(loader.add(path,
                     "const Shape = interface { pub const area = fn(&self): i32; };\n"
                     "const Box = struct { w: i32 };\n"
                     "const Blob = struct { w: i32 };\n"
                     "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
                     "impl !Shape for Blob {}\n"));
    auto        session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto  module{UNWRAP(session->analyze(path))};
    const auto& manager{session->get_manager()};
    CHECK(module->is_ok());

    const lsp::relation_index relations{manager};
    const auto                shape{UNWRAP(lsp::symbol_at(manager, *module, {0, 6}))};
    const auto                blob{UNWRAP(lsp::symbol_at(manager, *module, {2, 6}))};
    CHECK(relations.impls_of(shape).size() == 1);
    CHECK(relations.impls_for(blob).empty());
    // The names in its head are still uses of what they name
    CHECK(UNWRAP(lsp::symbol_at(manager, *module, {4, 6})) == shape);
    CHECK(UNWRAP(lsp::symbol_at(manager, *module, {4, 16})) == blob);
}

TEST_CASE("A symbol's record gathers its value, doc, deprecation, holder and visibility") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_symbol_record.gh"};
    CHECK(loader.add(path,
                     "/// How many fit\n"
                     "pub const LIMIT: i32 = 4 + 6;\n"
                     "const Box = struct {\n"
                     "    pub w: i32,\n"
                     "    @[deprecated(\"use `w`\")]\n"
                     "    const width = fn(&self): i32 { return self.w; };\n"
                     "};\n"
                     "pub const main = fn(): i32 {\n"
                     "    let b = Box{ .w = LIMIT };\n"
                     "    return b.w;\n"
                     "};\n"));
    auto        session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto  module{UNWRAP(session->analyze(path))};
    const auto& manager{session->get_manager()};
    const auto  record_at{[&](source_location at) {
        return UNWRAP(lsp::record_of(UNWRAP(lsp::symbol_at(manager, *module, at))));
    }};

    // From a use, the record is the declaration's
    const auto limit{record_at({8, 22})};
    CHECK(limit.name == "LIMIT");
    CHECK(limit.kind == sema::index::symbol_kind::CONSTANT);
    CHECK(limit.value == std::string_view{"10"});
    CHECK(limit.doc == std::string_view{"How many fit"});
    CHECK(limit.is_public);
    CHECK(limit.container.empty());
    CHECK_FALSE(limit.deprecation);
    CHECK(UNWRAP(limit.type).to_string() == "i32");

    const auto width{record_at({5, 10})};
    CHECK(width.container == "Box");
    CHECK_FALSE(width.is_public);
    CHECK(width.deprecation == std::string{"use `w`"});
    CHECK_FALSE(width.value);

    const auto field{record_at({9, 13})};
    CHECK(field.kind == sema::index::symbol_kind::FIELD);
    CHECK(field.container == "Box");
    CHECK(field.is_public);
}

} // namespace ghoti::tests
