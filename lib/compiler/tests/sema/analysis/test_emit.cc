#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("GIR array indexing bounds checking") {
    auto ctx{helpers::checked_program(R"(
        const get_elem = fn(arr: [5]i32, i: usize): i32 {
            return arr[i];
        };

        const set_elem = fn(arr: [5]i32, i: usize, val: i32): void {
            let mut copy: [5]mut i32 = arr;
            copy[i] = val;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // The two user functions plus the `weak` `panic_handler` pulled in for the bounds checks.
    REQUIRE(gir_mod.get_functions().size() == 3);
    bool saw_panic_handler{false};
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name() == "panic_handler") {
            saw_panic_handler = true;
            continue;
        }

        const auto dump_text{helpers::dump_gir(UNWRAP(fn))};
        CHECK(dump_text.contains("lt bool"));
        CHECK(dump_text.contains("cond_goto"));
        CHECK(dump_text.contains("call @panic_handler"));
        CHECK(dump_text.contains("unreachable"));
        CHECK(dump_text.contains("get_element_ptr"));
    }
    CHECK(saw_panic_handler);
}

TEST_CASE("GIR @panic lowers to an overridable panic_handler call") {
    auto ctx{helpers::checked_program(R"(
        const boom = fn(): void {
            @panic("kaboom");
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 2);

    stdx::option<const gir::function&> boom;
    bool                               saw_panic_handler{false};
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name() == "boom") { boom.emplace(fn); }
        if (fn->get_name() == "panic_handler") { saw_panic_handler = true; }
    }
    CHECK(saw_panic_handler);

    const auto dump_text{helpers::dump_gir(UNWRAP(boom))};
    CHECK(dump_text.contains("call @panic_handler"));
    CHECK(dump_text.contains("\"kaboom\""));
    CHECK(dump_text.contains("unreachable"));
}

TEST_CASE("GIR a reached `unreachable` routes through panic_handler") {
    auto ctx{helpers::checked_program(R"(
        const pick = fn(b: bool): i32 {
            if (b) { return 1; }
            unreachable;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    stdx::option<const gir::function&> pick;
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name() == "pick") { pick.emplace(fn); }
    }

    const auto dump_text{helpers::dump_gir(UNWRAP(pick))};
    CHECK(dump_text.contains("call @panic_handler"));
}

TEST_CASE("GIR array literal stack allocation and initialization") {
    auto ctx{helpers::checked_program(R"(
        const test_array_lit = fn(): i32 {
            let mut a: [3]i32 = [3]i32{ 10, 20, 30 };
            return a[1];
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // `test_array_lit` plus the `weak` `panic_handler` pulled in for the `a[1]` bounds check.
    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("alloca"));
    CHECK(dump_text.contains("get_element_ptr"));
}

TEST_CASE("GIR extern decls default to the \"c\" ABI target") {
    auto ctx{helpers::checked_program(R"(
        extern const puts: fn(s: ^u8): i32;
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    CHECK(gir_mod.get_functions()[0]->get_abi_name() == "c");
    CHECK(gir_mod.get_required_libraries().empty());
}

TEST_CASE("GIR extern decls record an explicit ABI target") {
    auto ctx{helpers::checked_program(R"(
        extern("kernel32") const GetLastError: fn(): void;
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    CHECK(gir_mod.get_functions()[0]->get_abi_name() == "kernel32");

    const auto libraries{gir_mod.get_required_libraries()};
    REQUIRE(libraries.size() == 1);
    CHECK(libraries[0] == "kernel32");
}

TEST_CASE("GIR required libraries are deduplicated") {
    auto ctx{helpers::checked_program(R"(
        extern("kernel32") const GetLastError: fn(): void;
        extern("kernel32") const GetCurrentProcessId: fn(): void;
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    const auto libraries{gir_mod.get_required_libraries()};
    REQUIRE(libraries.size() == 1);
    CHECK(libraries[0] == "kernel32");
}

TEST_CASE("GIR builtins cast operations") {
    auto ctx{helpers::checked_program(R"(
        const test_casts = fn(x: i32, ptr: ^i32): usize {
            let w = @as(i64, x);
            let u = @intFromPtr(ptr);
            return u;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("widen_cast"));
    CHECK(dump_text.contains("int_from_ptr"));
}

TEST_CASE("GIR emit_gir integration in pipeline") {
    auto ctx{helpers::checked_program(R"(
        const compute = fn(a: i32, b: i32): i32 {
            return a * b + 1;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};
    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "compute");

    const auto dump_text{helpers::dump_gir(fn)};
    CHECK(dump_text.contains("mul i32"));
    CHECK(dump_text.contains("add i32"));
    CHECK(dump_text.contains("ret i32"));
}

TEST_CASE("GIR linkage and visibility attributes") {
    auto ctx{helpers::checked_program(R"(
        export const exp_fn = fn(): void {};
        pub const pub_fn = fn(): void {};
        const priv_fn = fn(): void {};
        export let exp_global: i32 = 10;
        pub const pub_global: i32 = 20;
        const priv_global: i32 = 30;
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};
    for (const auto fn : gir_mod.get_functions()) {
        if (fn->get_name() == "exp_fn") {
            CHECK(fn->get_linkage() == gir::linkage::EXPORT);
        } else if (fn->get_name() == "pub_fn") {
            CHECK(fn->get_linkage() == gir::linkage::PUBLIC);
        } else if (fn->get_name() == "priv_fn") {
            CHECK(fn->get_linkage() == gir::linkage::INTERNAL);
        }
    }

    for (const auto glob : gir_mod.get_globals()) {
        if (glob->name == "exp_global") {
            CHECK(glob->linkage == gir::linkage::EXPORT);
        } else if (glob->name == "pub_global") {
            CHECK(glob->linkage == gir::linkage::PUBLIC);
        } else if (glob->name == "priv_global") {
            CHECK(glob->linkage == gir::linkage::INTERNAL);
        }
    }
}

TEST_CASE("GIR slice indexing and fat pointer operations") {
    auto ctx{helpers::checked_program(R"(
        const slice_ops = fn(s: []i32, i: usize): i32 {
            return s[i];
        };
    )")};

    // `slice_ops` plus the `weak` `panic_handler` pulled in for the `s[i]` bounds check.
    auto& gir_mod{helpers::program_gir(*ctx)};
    REQUIRE(gir_mod.get_functions().size() == 2);

    // Fat pointer field extraction (ptr at 0, len at 1), bounds check, and load
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("get_element_ptr"));
    CHECK(dump_text.contains("lt bool"));
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("unreachable"));
    CHECK(dump_text.contains("load"));
}

TEST_CASE("GIR indirect call formatting") {
    auto ctx{helpers::checked_program(R"(
        const target = fn(x: i32): i32 {
            return x + 1;
        };
        const call_indirect = fn(): i32 {
            let mut fptr: ^fn(n: i32): i32 = target;
            return fptr(42);
        };
    )")};

    auto&      gir_mod{helpers::program_gir(*ctx)};
    const auto fn_it{std::ranges::find_if(
        gir_mod.get_functions(), [](const auto f) { return f->get_name() == "call_indirect"; })};
    REQUIRE(fn_it != gir_mod.get_functions().end());

    const auto dump_text{helpers::dump_gir(UNWRAP(*fn_it))};
    CHECK(dump_text.contains("call %"));
}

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

TEST_CASE("GIR match literal patterns and value yield") {
    auto ctx{helpers::checked_program(R"(
        const test_match = fn(x: i32): i32 {
            return match (x) {
                1 => 10,
                2 => 20,
                _ => 30,
            };
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "test_match");

    const auto dump_text{helpers::dump_gir(fn)};
    CHECK(dump_text.contains("eq bool"));
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR match enum patterns") {
    auto ctx{helpers::checked_program(R"(
        const Color = enum {
            RED,
            GREEN,
            BLUE,
        };

        const test_match_enum = fn(c: Color): i32 {
            return match (c) {
                .RED => 1,
                .GREEN => 2,
                .BLUE => 3,
            };
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("eq bool"));
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR match arm capture") {
    auto ctx{helpers::checked_program(R"(
        const UnionVal = union(enum) {
            int_val: i32,
            bool_val: bool,
        };

        const test_match_capture = fn(u: UnionVal): i32 {
            return match (u) {
                .int_val => |val| val + 10,
                _ => 0,
            };
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR struct initialization and field access") {
    auto ctx{helpers::checked_program(R"(
        const Point = struct {
            x: i32,
            y: i32,
        };

        const test_struct = fn(): i32 {
            let mut p: Point = Point{ .x = 10, .y = 20 };
            return p.x + p.y;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{*gir_mod.get_functions()[0]};
    CHECK(fn.get_name() == "test_struct");

    const auto dump_text{helpers::dump_gir(fn)};
    CHECK(dump_text.contains("alloca"));
    CHECK(dump_text.contains("get_element_ptr"));
    CHECK(dump_text.contains("store"));
    CHECK(dump_text.contains("load"));
    CHECK(dump_text.contains("add i32"));
}

TEST_CASE("GIR struct field assignment and compound assignment") {
    auto ctx{helpers::checked_program(R"(
        const Point = struct {
            x: i32,
            y: i32,
        };

        const test_mutate = fn(): i32 {
            let mut p: Point = .{ .x = 1, .y = 2 };
            p.x = 42;
            p.y += 10;
            return p.x + p.y;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("get_element_ptr"));
    CHECK(dump_text.contains("store"));
    CHECK(dump_text.contains("add i32"));
}

TEST_CASE("GIR array index expression and assignment") {
    auto ctx{helpers::checked_program(R"(
        const test_array = fn(arr: [4]i32, i: usize): i32 {
            return arr[i];
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // `test_array` plus the `weak` `panic_handler` pulled in for the `arr[i]` bounds check.
    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("get_element_ptr"));
    CHECK(dump_text.contains("load"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR address_of and dereference") {
    auto ctx{helpers::checked_program(R"(
        const test_ptr = fn(x: i32): i32 {
            let mut a: i32 = x;
            let p: ^mut i32 = ^mut a;
            *p = 99;
            return *p;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 2);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("address_of"));
    CHECK(dump_text.contains("store"));
    CHECK(dump_text.contains("load"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR defer at block exit with LIFO execution") {
    auto ctx{helpers::checked_program(R"(
        const test_defer = fn(): i32 {
            let mut a: i32 = 0;
            {
                defer a = a * 2;
                defer a = a + 10;
                a = 1;
            }
            return a;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};

    // First defer (+10) then second defer (*2) must appear in that order before return
    const auto plus_pos{dump_text.find("add i32")};
    const auto mul_pos{dump_text.find("mul i32")};
    CHECK(plus_pos != std::string::npos);
    CHECK(mul_pos != std::string::npos);
    CHECK(plus_pos < mul_pos);
}

TEST_CASE("GIR defer at early return triggers unwinding") {
    auto ctx{helpers::checked_program(R"(
        const test_defer_return = fn(x: i32): i32 {
            let mut a: i32 = 0;
            defer a = 100;
            if (x > 0) {
                return 1;
            }
            return 2;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    // Defer store (100) must be present in return paths
    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("store 100"));
}

TEST_CASE("GIR defer at loop break and continue unwinding") {
    auto ctx{helpers::checked_program(R"(
        const test_defer_loop = fn(): i32 {
            let mut sum: i32 = 0;
            let mut i: i32 = 0;
            while (i < 10) {
                defer i = i + 1;
                if (i == 5) {
                    break;
                }
                if (i == 2) {
                    continue;
                }
                sum = sum + i;
            }
            return sum;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};

    // Defer expression (i = i + 1) must be emitted across break, continue, and loop fallthrough
    CHECK(dump_text.contains("add i32"));
    CHECK(dump_text.contains("goto"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR match on boolean patterns") {
    auto ctx{helpers::checked_program(R"(
        const test_match_bool = fn(flag: bool): i32 {
            return match (flag) {
                true => 1,
                false => 0,
            };
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("eq bool"));
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("GIR structs with nested struct field access") {
    auto ctx{helpers::checked_program(R"(
        const Inner = struct {
            val: i32,
        };

        const Outer = struct {
            inner: Inner,
            scale: i32,
        };

        const test_nested = fn(): i32 {
            let mut o: Outer = Outer{
                .inner = Inner{ .val = 7 },
                .scale = 6,
            };
            return o.inner.val * o.scale;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto dump_text{helpers::dump_gir(UNWRAP(gir_mod.get_functions()[0]))};
    CHECK(dump_text.contains("get_element_ptr"));
    CHECK(dump_text.contains("mul i32"));
    CHECK(dump_text.contains("ret"));
}

TEST_CASE("Comprehensive program lowering") {
    auto ctx{helpers::checked_program(R"(
        const Point = struct {
            x: i32,
            y: i32,
        };

        const max = fn(a: auto, b: auto): auto {
            if (a > b) {
                return a;
            }
            return b;
        };

        const transform = fn(p: Point): i32 {
            let mut res: i32 = 0;
            defer res = res + 100;

            let mx = max(p.x, p.y);
            let mut i: i32 = 0;
            while (i < 3) {
                res += mx;
                i += 1;
            }

            return res;
        };

        test "run_transform" {
            let p = Point{ .x = 10, .y = 20 };
            let ans = transform(p);
        }
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("fn max__i32_i32"));
    CHECK(dump_text.contains("fn transform"));
    CHECK(dump_text.contains("test \"run_transform\""));
    CHECK(dump_text.contains("alloca"));
    CHECK(dump_text.contains("store"));
    CHECK(dump_text.contains("load"));
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("call @max__i32_i32"));
}

} // namespace ghoti::tests
