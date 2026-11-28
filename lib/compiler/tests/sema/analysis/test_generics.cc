#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/handle.hh"
#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/analysis_run.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("Each binding of a generic function is one instance", "[uir]") {
    const auto run{helpers::uir_accepted(R"(
        const id = fn(x: auto): auto { return x; };
        const shifted = fn(comptime by: i32, x: i32): i32 { return x + by; };
        pub const main = fn(): i32 {
            let a: i64 = 4;
            let wide = id(a);
            return id(1i32) + id(2i32) + shifted(10, 1) + shifted(10, 2);
        };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("fn id__i32(x: i32) -> i32"));
    CHECK(gir.contains("fn id__i64(x: i64) -> i64"));
    CHECK(gir.contains("fn shifted__i32_i32_cx10(x: i32) -> i32"));
    CHECK(gir.find("fn id__i32(") == gir.rfind("fn id__i32("));
}

TEST_CASE("A type constructor's instances are one type per argument list", "[uir]") {
    const auto run{helpers::uir_accepted(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                pub const get = fn(&self): T { return self.v; };
            };
        };
        const A = Box(u8);
        const B = Box(u8);
        const C = Box(i64);
        pub const main = fn(): i32 {
            let a: A = .{ .v = 1 };
            let b: B = .{ .v = 2 };
            let c: C = .{ .v = 3 };
            let wide = c.get();
            return @as(i32, a.get()) + @as(i32, b.get());
        };
    )")};
    CHECK(run.type_name("A") == "Box(u8)");
    CHECK(run.type_name("C") == "Box(i64)");
    const auto gir{run.gir()};
    CHECK(gir.contains("fn Box__u8.get("));
    CHECK(gir.contains("fn Box__i64.get("));
    CHECK(gir.find("fn Box__u8.get(") == gir.rfind("fn Box__u8.get("));
}

TEST_CASE("Q13: a parameterized impl's unusable body compiles until the method is used", "[uir]") {
    constexpr std::string_view IMPL{R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Box(T) {
            pub const bumped = fn(&self): T { return self.v + 1; };
        }
    )"};

    // `bool + 1` has no meaning, but nothing asks for `Box(bool).bumped`
    const auto unused{helpers::uir_accepted(std::string{IMPL} + R"(
        pub const main = fn(): i32 {
            let b: Box(bool) = .{ .v = true };
            let n: Box(i32) = .{ .v = 41 };
            return n.bumped();
        };
    )")};
    CHECK_FALSE(unused.gir().contains("Box__bool.bumped"));

    const auto used{helpers::uir_rejected(std::string{IMPL} + R"(
        pub const main = fn(): i32 {
            let b: Box(bool) = .{ .v = true };
            _ = b.bumped();
            return 0;
        };
    )")};
    CHECK(used.codes() == std::vector{error::OPERATOR_TYPE_MISMATCH});
}

TEST_CASE("An interface default method is instantiated for its implementing type", "[uir]") {
    const auto run{helpers::uir_accepted(R"(
        const Adder = interface {
            pub const step = fn(&self): i32;
            pub const twice = fn(&self): i32 { return self.step() + self.step(); };
        };
        const One = struct { by: i32 };
        impl Adder for One { pub const step = fn(&self): i32 { return self.by; }; }
        pub const main = fn(): i32 {
            let o = One{ .by = 21 };
            return o.twice();
        };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("fn twice(self: &struct) -> i32"));
    CHECK(gir.contains("call @step(param.0)"));
}

TEST_CASE("An argument that doesn't implement an `impl` bound is reported", "[uir]") {
    const auto run{helpers::uir_rejected(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Sq = struct { s: i32 };
        const measure = fn(x: &impl Shape): i32 { return x.area(); };
        pub const main = fn(): i32 {
            let q = Sq{ .s = 3 };
            return measure(&q);
        };
    )")};
    CHECK(run.codes() == std::vector{error::UNSATISFIED_BOUND});
    CHECK(run.messages() ==
          std::vector<std::string>{"`Sq` does not implement `Shape` required by parameter `x`"});
}

TEST_CASE("A `&dyn I` coercion builds one vtable per implementing type", "[uir]") {
    const auto run{helpers::uir_accepted(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Sq = struct { s: i32 };
        impl Shape for Sq { pub const area = fn(&self): i32 { return self.s * self.s; }; }
        const total = fn(x: &dyn Shape): i32 { return x.area(); };
        pub const main = fn(): i32 {
            let a = Sq{ .s = 2 };
            let b = Sq{ .s = 3 };
            return total(&a) + total(&b);
        };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("global_addr @__vtable.0"));
    CHECK_FALSE(gir.contains("__vtable.1"));
}

TEST_CASE("A `mut?` method's result takes the mutability of its object", "[uir]") {
    const auto run{helpers::uir_rejected(R"(
        const S = struct {
            v: i32,
            pub const at = fn(&mut? self): &mut? i32 { return &mut? self.v; };
        };
        pub const main = fn(): i32 {
            let mut a = S{ .v = 1 };
            let b = S{ .v = 2 };
            let ra = a.at();
            let rb = b.at();
            *ra = 5;
            *rb = 6;
            return 0;
        };
    )")};
    CHECK(run.codes() == std::vector{error::ASSIGNMENT_TO_CONST});
}

TEST_CASE("Declaration auto without initializer fails") {
    helpers::expect_diagnostics("let mut a: auto = undefined;",
                                sema::diagnostic{"Type 'auto' requires an initializer expression",
                                                 sema::error::AUTO_WITHOUT_INITIALIZER,
                                                 std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal auto usage in type aliases and function types") {
    SECTION("Type alias cannot be auto") {
        helpers::expect_diagnostics("const A = auto;",
                                    sema::diagnostic{"Type aliases cannot be 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 10UZ}});
    }

    SECTION("Function pointer type cannot have auto parameter") {
        helpers::expect_diagnostics(
            "let mut f: fn(x: auto): i32 = undefined;",
            sema::diagnostic{"Function types cannot have 'auto' parameter types",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 17UZ}});
    }

    SECTION("Function pointer type cannot have auto return type") {
        helpers::expect_diagnostics(
            "let mut f: fn(n: i32): auto = undefined;",
            sema::diagnostic{"Function types cannot have 'auto' return type",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 23UZ}});
    }

    SECTION("Array type cannot have auto element type") {
        helpers::expect_diagnostics(
            "let mut a: [5]auto = undefined;",
            sema::diagnostic{"Array elements can only have type 'auto' in a function parameter",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 14UZ}});

        helpers::expect_diagnostics(
            "let mut a: []auto = undefined;",
            sema::diagnostic{"Array elements can only have type 'auto' in a function parameter",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 13UZ}});
    }
}

TEST_CASE("Generic function instantiation error handling") {
    SECTION("Type error inside generic function body poisons call site") {
        helpers::expect_diagnostics(
            R"(
            const bad = fn(x: auto): auto {
                return x.non_existent_field;
            };
            const res = bad(42i32);
        )",
            sema::diagnostic{"A value of type 'i32' has no field named 'non_existent_field'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 23UZ}});
    }
}

TEST_CASE("Illegal auto usage in structural types") {
    SECTION("Struct field without default value") {
        helpers::expect_diagnostics("const S = struct { a: auto, };",
                                    sema::diagnostic{"Struct field 'a' cannot have type 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 22UZ}});
    }

    SECTION("Union field cannot have auto") {
        helpers::expect_diagnostics("const U = union(enum) { a: auto, };",
                                    sema::diagnostic{"Union field 'a' cannot have type 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 27UZ}});
    }
}

TEST_CASE("GIR single monomorphized instantiation") {
    auto ctx{helpers::checked_program(R"(
        const identity = fn(x: auto): auto {
            return x;
        };

        const test_fn = fn(): i32 {
            return identity(42i32);
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 2);
    bool has_identity_i32{false}, has_test_fn{false};
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name() == "identity__i32") {
            has_identity_i32 = true;
            CHECK(fn->get_params().size() == 1);
            CHECK(sema::type_kind_display_name(
                      fn->get_type().get_data().as<sema::types::function>().return_type) == "i32");
        } else if (fn->get_name() == "test_fn") {
            has_test_fn = true;
            const auto dump_text{helpers::dump_gir(UNWRAP(fn))};
            CHECK(dump_text.contains("call @identity__i32"));
        }
    }

    CHECK(has_identity_i32);
    CHECK(has_test_fn);
}

TEST_CASE("GIR comptime parameter monomorphizes per value") {
    auto ctx{helpers::checked_program(R"(
        const shifted = fn(comptime by: i32, x: i32): i32 {
            return x + by;
        };

        const test_fn = fn(): i32 {
            return shifted(10, 1) + shifted(100, 2) + shifted(10, 3);
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    ankerl::unordered_dense::set<std::string_view> shifted_variants;
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name().starts_with("shifted__")) {
            shifted_variants.insert(fn->get_name());
            // `comptime by` is erased from the signature; only the runtime `x` remains.
            REQUIRE(fn->get_params().size() == 1);
            CHECK(fn->get_params()[0]->name == "x");
        }
    }
    CHECK(shifted_variants.size() == 2);
}

TEST_CASE("GIR comptime parameter sizes a type per instantiation") {
    auto ctx{helpers::checked_program(R"(
        const room = fn(comptime n: usize): usize { return @sizeOf([n]i32); };

        const test_fn = fn(): usize {
            return room(2uz) + room(5uz);
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    ankerl::unordered_dense::set<std::string> rets;
    for (const auto& fn : gir_mod.get_functions()) {
        if (!fn->get_name().starts_with("room__")) { continue; }
        rets.insert(helpers::dump_gir(UNWRAP(fn)));
    }
    // Two instantiations with different bodies: [2]i32 -> 8, [5]i32 -> 20.
    REQUIRE(rets.size() == 2);
}

TEST_CASE("GIR comptime struct value dedups regardless of field order") {
    auto ctx{helpers::checked_program(R"(
        const P = struct { x: i32, y: i32 };
        const dot = fn(comptime p: P): i32 { return p.x + p.y; };

        const test_fn = fn(): i32 {
            return dot(P{ .x = 1, .y = 2 }) + dot(P{ .y = 2, .x = 1 }) + dot(P{ .x = 9, .y = 9 });
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    ankerl::unordered_dense::set<std::string_view> dot_variants;
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name().starts_with("dot__")) { dot_variants.insert(fn->get_name()); }
    }
    CHECK(dot_variants.size() == 2);
}

TEST_CASE("GIR multiple instantiations with diverse types") {
    auto ctx{helpers::checked_program(R"(
        const add = fn(a: auto, b: auto): auto {
            return a + b;
        };

        const test_multi = fn(x: i32, y: i32, u: f64, v: f64): void {
            let r1 = add(x, y);
            let r2 = add(u, v);
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 3);
    bool has_add_i32{false}, has_add_f64{false}, has_test_multi{false};
    for (const auto& fn : gir_mod.get_functions()) {
        if (fn->get_name() == "add__i32_i32") {
            has_add_i32 = true;
            CHECK(fn->get_params().size() == 2);
            CHECK(sema::type_kind_display_name(
                      fn->get_type().get_data().as<sema::types::function>().return_type) == "i32");
        } else if (fn->get_name() == "add__f64_f64") {
            has_add_f64 = true;
            CHECK(fn->get_params().size() == 2);
            CHECK(fn->get_type().get_data().as<sema::types::function>().return_type.get_kind() ==
                  sema::type_kind::F64);
        } else if (fn->get_name() == "test_multi") {
            has_test_multi = true;
            const auto dump_text{helpers::dump_gir(UNWRAP(fn))};
            CHECK(dump_text.contains("call @add__i32_i32"));
            CHECK(dump_text.contains("call @add__f64_f64"));
        }
    }

    CHECK(has_add_i32);
    CHECK(has_add_f64);
    CHECK(has_test_multi);
}

TEST_CASE("Functions taking function pointer types do not trigger monomorphization") {
    auto ctx{helpers::checked_program(R"(
        pub const main = fn(): void {
            a(b);
            a(c);
        };

        const a = fn(func: ^fn(): void): void {};
        const b = fn(): void {};
        const c = fn(): void {};
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    bool has_main{false};
    bool has_a{false};
    bool has_b{false};
    bool has_c{false};

    for (const auto& fn : gir_mod.get_functions()) {
        const auto name{fn->get_name()};
        CHECK_FALSE(name.contains("a__"));
        if (name == "main") {
            has_main = true;
            const auto dump_text{helpers::dump_gir(UNWRAP(fn))};
            // Each thin function is wrapped into the erased `^fn` pair before the single `a`
            CHECK(dump_text.contains("make_callable ^fn(): void \"b\""));
            CHECK(dump_text.contains("make_callable ^fn(): void \"c\""));
        } else if (name == "a") {
            has_a = true;
            CHECK(fn->get_params().size() == 1);
        } else if (name == "b") {
            has_b = true;
        } else if (name == "c") {
            has_c = true;
        }
    }

    CHECK(has_main);
    CHECK(has_a);
    CHECK(has_b);
    CHECK(has_c);
}

} // namespace ghoti::tests
