#include <string>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

auto find_call_instruction(const gir::segment& seg) -> stdx::option<const gir::instruction&> {
    for (const auto inst : seg.get_instructions()) {
        if (inst->kind == gir::instruction_kind::CALL) { return *inst; }
    }
    return stdx::none;
}

} // namespace

TEST_CASE("Emitter linear function with binary arithmetic") {
    auto ctx{helpers::checked_program(R"(
        const add = fn(a: i32, b: i32): i32 {
            return a + b;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{*gir_mod.get_functions()[0]};
    CHECK(fn.get_name() == "add");
    REQUIRE(fn.get_params().size() == 2);
    CHECK(fn.get_params()[0]->name == "a");
    CHECK(fn.get_params()[1]->name == "b");

    REQUIRE(fn.get_segments().size() == 1);
    const auto& entry{*fn.get_segments()[0]};
    REQUIRE(entry.get_instructions().size() == 2);

    // Instruction 0: %0: i32 = add param.0, param.1
    const auto& inst0{*entry.get_instructions()[0]};
    CHECK(inst0.kind == gir::instruction_kind::ADD);
    CHECK(UNWRAP(inst0.result).is_temp());
    REQUIRE(inst0.operands.size() == 2);
    CHECK(inst0.operands[0].is<gir::local_id>());
    CHECK(inst0.operands[0].as<gir::local_id>().is_param());
    CHECK(inst0.operands[1].is<gir::local_id>());
    CHECK(inst0.operands[1].as<gir::local_id>().is_param());

    // Instruction 1: ret %0
    const auto& inst1{*entry.get_instructions()[1]};
    CHECK(inst1.kind == gir::instruction_kind::RET);
    REQUIRE(inst1.operands.size() == 1);
    CHECK(inst1.operands[0].is<gir::local_id>());
    CHECK(inst1.operands[0].as<gir::local_id>() == *inst0.result);

    // Verify dump output
    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("fn add(a: i32, b: i32) -> i32"));
    CHECK(dump_text.contains("%0 = add i32 param.0, param.1"));
    CHECK(dump_text.contains("ret i32 %0"));
}

TEST_CASE("Emitter local variable alloca, store, load, and compound assignment") {
    auto ctx{helpers::checked_program(R"(
        const compute = fn(x: i32): i32 {
            let mut acc: i32 = x;
            acc += 5;
            return acc;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{*gir_mod.get_functions()[0]};
    CHECK(fn.get_name() == "compute");

    REQUIRE(fn.get_segments().size() == 1);
    const auto& entry{*fn.get_segments()[0]};

    REQUIRE(entry.get_instructions().size() >= 6);

    CHECK(entry.get_instructions()[0]->kind == gir::instruction_kind::ALLOCA); // alloca slot.0: i32
    CHECK(entry.get_instructions()[1]->kind ==
          gir::instruction_kind::STORE); // store slot.0, param.0
    CHECK(entry.get_instructions()[2]->kind ==
          gir::instruction_kind::LOAD);                                     // %1: i32 = load slot.0
    CHECK(entry.get_instructions()[3]->kind == gir::instruction_kind::ADD); // %2: i32 = add %1, 5
    CHECK(entry.get_instructions()[4]->kind == gir::instruction_kind::STORE); // store slot.0, %2
    CHECK(entry.get_instructions()[5]->kind ==
          gir::instruction_kind::LOAD);                                     // %3: i32 = load slot.0
    CHECK(entry.get_instructions()[6]->kind == gir::instruction_kind::RET); // ret %3
}

TEST_CASE("Emitter test blocks") {
    auto ctx{helpers::checked_program(R"(
        test "simple addition test" {
            let mut res: i32 = 2 + 3;
        }
        test {
            let mut res: i32 = 2 + 3;
        }
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto& test_fn{*gir_mod.get_functions()[0]};
    CHECK(test_fn.get_test_desc() == "simple addition test");
    CHECK(test_fn.get_is_test());

    const auto& anon_test_fn{*gir_mod.get_functions()[1]};
    CHECK(anon_test_fn.get_test_desc() == "anonymous_test0");
    CHECK(anon_test_fn.get_is_test());
}

TEST_CASE("Anonymous function expression and local lambda binding") {
    auto ctx{helpers::checked_program(R"(
        const run = fn(x: i32): i32 {
            const add_one = fn(v: i32): i32 {
                return v + 1;
            };
            return add_one(x);
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // Expecting 2 functions: "run" and the nested "anonymous_fn0"
    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto& fn0{*gir_mod.get_functions()[0]};
    CHECK(fn0.get_name() == "run");

    const auto& fn1{*gir_mod.get_functions()[1]};
    CHECK(fn1.get_name().starts_with("localfn."));
    REQUIRE(fn1.get_params().size() == 1);
    CHECK(fn1.get_params()[0]->name == "v");

    // The call inside run should target the local function
    const auto& run_seg{*fn0.get_segments()[0]};
    const auto& call_inst{UNWRAP(find_call_instruction(run_seg))};
    CHECK(call_inst.callee_name == fn1.get_name());
}

TEST_CASE("Deferred array underlying a reference parameter resolves to a concrete array") {
    auto ctx{helpers::checked_program(R"(
        const bump_first = fn(a: &mut [3uz]mut i32): void {
            a[0] = a[0] + 5;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // `bump_first` plus the `weak` `panic_handler` pulled in for the `a[0]` bounds checks.
    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto& fn{*gir_mod.get_functions()[0]};
    REQUIRE(fn.get_params().size() == 1);

    const auto& param_type{fn.get_params()[0]->type};
    REQUIRE(param_type.get_kind() == sema::type_kind::REFERENCE);
    const auto& ref_data{UNWRAP(param_type.get_data().as_opt<sema::types::reference>())};

    CHECK(ref_data.underlying.get_kind() == sema::type_kind::ARRAY);
    const auto& arr_data{UNWRAP(ref_data.underlying.get_data().as_opt<sema::types::array>())};
    CHECK(arr_data.len == 3);
    CHECK_FALSE(ref_data.underlying.is_constant());
}

} // namespace ghoti::tests
