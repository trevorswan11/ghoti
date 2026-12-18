#include <algorithm>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "compiler/gir/dumper.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/segment.hh"
#include "compiler/gir/verifier.hh"

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view PROGRAM{R"(
    const P = struct { a: [8]i64, b: i64 };
    pub const make = fn(x: i64): P { return .{ .a = @splat(x), .b = x }; };
    pub const use = fn(x: i64): i64 {
        let p = make(x);
        return p.b;
    };
)"};

// `use` writes `make`'s result into `p`, and `make` builds its literal in its result slot
auto place_by_hand(gir::module_t& mod) -> void {
    helpers::place_call_by_hand(helpers::function_named(mod, "use"));
    helpers::place_result_by_hand(helpers::function_named(mod, "make"));
}

[[nodiscard]] auto reported(const gir::module_t& mod, std::string_view text) -> bool {
    return gir::format_violations(gir::verify(mod)).contains(text);
}

} // namespace

TEST_CASE("a call writing into a slot and a body building in its result slot verify and dump") {
    auto run{helpers::analyze_source(PROGRAM)};
    REQUIRE(run->out->succeeded());
    auto& mod{*run->out->gir};
    place_by_hand(mod);
    CHECK(gir::format_violations(gir::verify(mod)).empty());

    std::ostringstream ss;
    gir::dumper        d{ss};
    d.dump(helpers::function_named(mod, "use"));
    d.dump(helpers::function_named(mod, "make"));
    const auto dumped{ss.view()};
    CHECK(dumped.contains("call @make("));
    CHECK(dumped.contains(") -> %"));
    CHECK(dumped.contains("get_element_ptr [8]i64 result, 0"));
    CHECK(dumped.contains(" result\n"));
}

TEST_CASE("the GIR verifier reports misplaced results") {
    auto run{helpers::analyze_source(PROGRAM)};
    REQUIRE(run->out->succeeded());
    auto& mod{*run->out->gir};

    SECTION("a call that both yields its result and writes it") {
        auto& call{
            helpers::first_of(helpers::function_named(mod, "use"), gir::instruction_kind::CALL)};
        call.destination = gir::value{gir::local_id::make_param(0), *call.type};
        CHECK(reported(mod, "both yields its result and writes it to a slot"));
    }

    SECTION("a slot of another type") {
        auto& use{helpers::function_named(mod, "use")};
        auto& call{helpers::first_of(use, gir::instruction_kind::CALL)};
        auto& param{use.get_params().front()};
        call.destination = gir::value{param->id, param->type};
        call.result      = stdx::none;
        CHECK(reported(mod, "into a slot of 'i64'"));
    }

    SECTION("a result slot the function doesn't have") {
        auto& use{helpers::function_named(mod, "use")};
        auto& call{helpers::first_of(use, gir::instruction_kind::CALL)};
        call.destination = gir::value{gir::local_id::make_result(500), *call.type};
        call.result      = stdx::none;
        CHECK(reported(mod, "uses a result slot the function doesn't have"));
    }

    SECTION("returning nothing without a result slot") {
        helpers::first_of(helpers::function_named(mod, "make"), gir::instruction_kind::RET)
            .operands = {};
        CHECK(reported(mod, "returns nothing from a function returning"));
    }

    SECTION("returning a value past the result slot") {
        auto& make{helpers::function_named(mod, "make")};
        DISCARD(make.make_result_slot());
        CHECK(reported(mod, "returns a value past its result slot"));
    }
}

} // namespace ghoti::tests
