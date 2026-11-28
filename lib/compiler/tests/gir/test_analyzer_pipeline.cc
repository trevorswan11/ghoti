#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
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

} // namespace ghoti::tests
