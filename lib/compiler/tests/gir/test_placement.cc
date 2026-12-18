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

[[nodiscard]] auto function_named(gir::module_t& mod, std::string_view name) -> gir::function& {
    for (const auto fn : mod.get_functions()) {
        if (fn->get_name() == name) { return *fn; }
    }
    FAIL("no function '" << name << "'");
    std::unreachable();
}

[[nodiscard]] auto first_of(gir::function& fn, gir::instruction_kind kind) -> gir::instruction& {
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind == kind) { return *inst; }
        }
    }
    FAIL("no " << gir::instruction_kind_name(kind) << " in '" << fn.get_name() << "'");
    std::unreachable();
}

auto erase(gir::function& fn, const gir::instruction& inst) -> void {
    for (const auto seg : fn.get_segments()) {
        auto& instructions{seg->get_instructions()};
        std::erase_if(instructions, [&](const auto at) { return at.get() == &inst; });
    }
}

// The store that takes `value`, the local it writes, and the alloca defining that local
struct stored_into {
    gir::instruction& store;
    gir::instruction& slot;
};

[[nodiscard]] auto store_of(gir::function& fn, gir::local_id value) -> stored_into {
    gir::instruction* store{nullptr};
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind == gir::instruction_kind::STORE && inst->operands[0].is_local() &&
                inst->operands[0].local() == value) {
                store = inst.get();
            }
        }
    }
    REQUIRE(store != nullptr);
    const auto written{store->result ? *store->result : store->operands[1].local()};
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind == gir::instruction_kind::ALLOCA && inst->result == written) {
                return {.store = *store, .slot = *inst};
            }
        }
    }
    FAIL("the store writes no alloca");
    std::unreachable();
}

// Every read of `from` in `fn` reads `to` instead
auto replace_local(gir::function& fn, gir::local_id from, gir::local_id to) -> void {
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            for (auto& operand : inst->operands) {
                if (operand.is_local() && operand.local() == from) { operand.data = to; }
            }
            if (inst->kind == gir::instruction_kind::STORE && inst->result == from) {
                inst->result = to;
            }
        }
    }
}

// `use` writes `make`'s result into `p`, and `make` builds its literal in its result slot
auto place_by_hand(gir::module_t& mod) -> void {
    auto& use{function_named(mod, "use")};
    auto& call{first_of(use, gir::instruction_kind::CALL)};
    auto [store, slot]{store_of(use, *call.result)};
    // The slot moves ahead of the call, where its definition dominates the use
    erase(use, slot);
    auto& entry{use.get_segments().front()->get_instructions()};
    entry.insert(entry.begin(), &slot);
    call.destination = gir::value{*slot.result, *slot.type};
    call.result      = stdx::none;
    erase(use, store);

    auto&             make{function_named(mod, "make")};
    auto&             ret{first_of(make, gir::instruction_kind::RET)};
    const auto        loaded{ret.operands[0].local()};
    gir::instruction* load{nullptr};
    for (const auto seg : make.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->result == loaded) { load = inst.get(); }
        }
    }
    REQUIRE(load != nullptr);
    const auto literal{load->operands[0].local()};
    const auto result{make.make_result_slot()};
    replace_local(make, literal, result);
    erase(make, *load);
    for (const auto seg : make.get_segments()) {
        std::erase_if(seg->get_instructions(),
                      [&](const auto at) { return at->result == literal; });
    }
    ret.operands = {};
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
    d.dump(function_named(mod, "use"));
    d.dump(function_named(mod, "make"));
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
        auto& call{first_of(function_named(mod, "use"), gir::instruction_kind::CALL)};
        call.destination = gir::value{gir::local_id::make_param(0), *call.type};
        CHECK(reported(mod, "both yields its result and writes it to a slot"));
    }

    SECTION("a slot of another type") {
        auto& use{function_named(mod, "use")};
        auto& call{first_of(use, gir::instruction_kind::CALL)};
        auto& param{use.get_params().front()};
        call.destination = gir::value{param->id, param->type};
        call.result      = stdx::none;
        CHECK(reported(mod, "into a slot of 'i64'"));
    }

    SECTION("a result slot the function doesn't have") {
        auto& use{function_named(mod, "use")};
        auto& call{first_of(use, gir::instruction_kind::CALL)};
        call.destination = gir::value{gir::local_id::make_result(500), *call.type};
        call.result      = stdx::none;
        CHECK(reported(mod, "uses a result slot the function doesn't have"));
    }

    SECTION("returning nothing without a result slot") {
        first_of(function_named(mod, "make"), gir::instruction_kind::RET).operands = {};
        CHECK(reported(mod, "returns nothing from a function returning"));
    }

    SECTION("returning a value past the result slot") {
        auto& make{function_named(mod, "make")};
        DISCARD(make.make_result_slot());
        CHECK(reported(mod, "returns a value past its result slot"));
    }
}

} // namespace ghoti::tests
