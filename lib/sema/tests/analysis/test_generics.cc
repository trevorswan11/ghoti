#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("Each binding of a generic function is one instance") {
    const auto run{helpers::analyze_accepted(R"(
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

TEST_CASE("A type constructor's instances are one type per argument list") {
    const auto run{helpers::analyze_accepted(R"(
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

TEST_CASE("Q13: a parameterized impl's unusable body compiles until the method is used") {
    constexpr std::string_view IMPL{R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Box(T) {
            pub const bumped = fn(&self): T { return self.v + 1; };
        }
    )"};

    // `bool + 1` has no meaning, but nothing asks for `Box(bool).bumped`
    const auto unused{helpers::analyze_accepted(std::string{IMPL} + R"(
        pub const main = fn(): i32 {
            let b: Box(bool) = .{ .v = true };
            let n: Box(i32) = .{ .v = 41 };
            return n.bumped();
        };
    )")};
    CHECK_FALSE(unused.gir().contains("Box__bool.bumped"));

    const auto used{helpers::analyze_rejected(std::string{IMPL} + R"(
        pub const main = fn(): i32 {
            let b: Box(bool) = .{ .v = true };
            _ = b.bumped();
            return 0;
        };
    )")};
    CHECK(used.codes() == std::vector{error::OPERATOR_TYPE_MISMATCH});
}

TEST_CASE("An interface default method is instantiated for its implementing type") {
    const auto run{helpers::analyze_accepted(R"(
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

TEST_CASE("An argument that doesn't implement an `impl` bound is reported") {
    const auto run{helpers::analyze_rejected(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Sq = struct { s: i32 };
        const measure = fn(x: &impl Shape): i32 { return x.area(); };
        pub const main = fn(): i32 {
            let q = Sq{ .s = 3 };
            return measure(&q);
        };
    )")};
    CHECK(run.codes() == std::vector{error::UNSATISFIED_BOUND});
}

TEST_CASE("A `&dyn I` coercion builds one vtable per implementing type") {
    const auto run{helpers::analyze_accepted(R"(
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

TEST_CASE("A `mut?` method's result takes the mutability of its object") {
    const auto run{helpers::analyze_rejected(R"(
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
    helpers::expect_diagnostics(
        "let mut a: auto = undefined;",
        sema::diagnostic{sema::error::AUTO_WITHOUT_INITIALIZER, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal auto usage in type aliases and function types") {
    SECTION("Type alias cannot be auto") {
        helpers::expect_diagnostics(
            "const A = auto;",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 0UZ}});
    }

    SECTION("Function pointer type cannot have auto parameter") {
        helpers::expect_diagnostics(
            "let mut f: fn(x: auto): i32 = undefined;",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 11UZ}});
    }

    SECTION("Function pointer type cannot have auto return type") {
        helpers::expect_diagnostics(
            "let mut f: fn(n: i32): auto = undefined;",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 11UZ}});
    }

    SECTION("Array type cannot have auto element type") {
        helpers::expect_diagnostics(
            "let mut a: [5]auto = undefined;",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 0UZ}});

        helpers::expect_diagnostics(
            "let mut a: []auto = undefined;",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 0UZ}});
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
            sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{2UZ, 24UZ}});
    }
}

TEST_CASE("Illegal auto usage in structural types") {
    SECTION("Struct field without default value") {
        helpers::expect_diagnostics(
            "const S = struct { a: auto, };",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 22UZ}});
    }

    SECTION("Union field cannot have auto") {
        helpers::expect_diagnostics(
            "const U = union(enum) { a: auto, };",
            sema::diagnostic{sema::error::ILLEGAL_AUTO_USAGE, std::pair{0UZ, 27UZ}});
    }
}

TEST_CASE("Single monomorphized instantiation") {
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
            CHECK(types::type_kind_display_name(
                      fn->get_type().get_data().as<types::function>().return_type) == "i32");
        } else if (fn->get_name() == "test_fn") {
            has_test_fn = true;
            const auto dump_text{helpers::dump_gir(UNWRAP(fn))};
            CHECK(dump_text.contains("call @identity__i32"));
        }
    }

    CHECK(has_identity_i32);
    CHECK(has_test_fn);
}

TEST_CASE("Comptime parameter monomorphizes per value") {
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

TEST_CASE("Comptime parameter sizes a type per instantiation") {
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

TEST_CASE("Comptime struct value dedups regardless of field order") {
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

TEST_CASE("Multiple instantiations with diverse types") {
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
            CHECK(types::type_kind_display_name(
                      fn->get_type().get_data().as<types::function>().return_type) == "i32");
        } else if (fn->get_name() == "add__f64_f64") {
            has_add_f64 = true;
            CHECK(fn->get_params().size() == 2);
            CHECK(fn->get_type().get_data().as<types::function>().return_type.get_kind() ==
                  types::type_kind::F64);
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

        const a = fn(func: ^dyn Fn(): void): void {};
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
            CHECK(dump_text.contains("make_callable ^dyn Fn(): void \"b\""));
            CHECK(dump_text.contains("make_callable ^dyn Fn(): void \"c\""));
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

TEST_CASE("An unmet bound on a call that leaves a default off is reported at that call") {
    constexpr std::string_view source{R"(
const keep = fn(f: impl Fn(): auto, tag: u32 = 0): u32 where @TypeOf(f): builtin.Owned {
    _ = f;
    return tag;
};
pub const main = fn(): i32 {
    let n: u32 = 1;
    return @intCast(i32, keep(fn(): u32 |&n| { return n; }ARGS));
};
)"};
    const auto                 with{[&](std::string_view args) {
        std::string text{source};
        text.replace(text.find("ARGS"), 4, args);
        return text;
    }};
    // The wrapper that fills the default in is no place anyone wrote
    for (const std::string_view args : {"", ", 3"}) {
        helpers::expect_diagnostics(
            with(args), sema::diagnostic{sema::error::UNMET_BOUND, std::pair{7UZ, 29UZ}});
    }
}

TEST_CASE("A function handed over by name has the return type its body infers") {
    helpers::expect_accepted(R"(
const call = fn(f: impl Fn(): auto): builtin.return_type(@TypeOf(f)) { return f(); };
const seven = fn(): auto { return @as(u32, 7); };
pub const main = fn(): i32 {
    let a: u32 = call(fn(): auto { return @as(u32, 7); });
    let b: u32 = call(seven);
    let c: u32 = call(fn(): auto |a| { return a; });
    comptime { @assert(builtin.return_type(@TypeOf(seven)) == u32); }
    return @intCast(i32, a + b + c);
};
)");
}

TEST_CASE("a generic body takes a reference to what is a reference in one of its instances") {
    CHECK(helpers::compile_and_run(R"(
const Pt = struct { x: i32 };
const keeps = fn(comptime T: type, x: T, f: auto): bool { return f(&x); };
const big = fn(x: &i32): bool { return *x > 4; };
const right = fn(q: &Pt): bool { return q.x > 4; };
const v: i32 = 5;
const p: Pt = .{ .x = 6 };
pub const main = fn(): i32 {
    comptime @assert(keeps(&i32, &v, big));
    let some: builtin.Option(&Pt) = .some(&p);
    @assert(some.is_some_and(right));
    @assert(keeps(i32, v, big) and keeps(&i32, &v, big) and keeps(&Pt, &p, right));
    return 0;
};
)") == 0);
    // Outside of one it is a mistake, as there is only one type it can be
    CHECK(helpers::analysis_diagnostics(R"(
pub const main = fn(): i32 { let v: i32 = 5; let r = &v; let s = &r; return *s; };
)")
              .errors[0]
              .get_error() == sema::error::ILLEGAL_REFERENCE_TO_REFERENCE);
}

TEST_CASE("the language's own types have the methods of the comparisons they implement") {
    CHECK(helpers::compile_and_run(R"(
@[derive(builtin.Comparable, builtin.Equatable)] const Flag = struct { on: bool };
const least = fn(comptime T: type, a: T, b: T): T where T: builtin.Comparable + builtin.Copy {
    return if (a.cmp(&b) == .gt) b else a;
};
const ordered = fn(comptime T: type, a: T, b: T): bool where T: builtin.PartialComparable {
    return a.partial_cmp(&b).is_some();
};
pub const main = fn(): i32 {
    let a: f64 = 1.0;
    let zero: f64 = 0.0;
    let word: []u8 = "ab";
    let next: []u8 = "b";
    @assert(ordered(f64, a, a) and !ordered(f64, a, zero / zero));
    @assert(least([]u8, next, word) == word and word.eq(&word) and !word.eq(&next));
    @assert(least(bool, true, false) == false);
    comptime @assert(least(u8, 9, 3) == 3);
    let on: Flag = .{ .on = true };
    @assert(!(on < Flag{ .on = false }) and false < word.eq(&word));
    comptime @assert(false < true and !(true <= false) and true > false and true >= true);
    let n: i32 = 12;
    return least(i32, 7, 9) + n.clamp(&1, &3);
};
)") == 10);
}

TEST_CASE("A `&mut? auto` parameter passes its argument's mutability on to the result") {
    CHECK(helpers::compile_and_run(R"(
const Pt = struct { x: i32 };
const at = fn(p: &mut? auto): &mut? i32 { return &mut? p.x; };
pub const main = fn(): i32 {
    let mut p: Pt = .{ .x = 1 };
    let x = at(&mut p);
    x += 8;
    let q: Pt = .{ .x = 3 };
    return p.x + *at(&q);
};
)") == 12);
    CHECK(helpers::analysis_diagnostics(R"(
const Pt = struct { x: i32 };
const at = fn(p: &mut? auto): &mut? i32 { return &mut? p.x; };
pub const main = fn(): i32 { let p: Pt = .{ .x = 1 }; let x = at(&p); x += 8; return p.x; };
)")
              .errors[0]
              .get_error() == sema::error::ASSIGNMENT_TO_CONST);
}

TEST_CASE("A field is borrowed through a reference at compile time") {
    CHECK(helpers::compile_and_run(R"(
const Pt = struct { x: i32, ys: [2]i32 };
const x_of = fn(p: &mut? Pt): &mut? i32 { return &mut? p.x; };
const last = fn(p: &Pt): &i32 { return &p.ys[1]; };
const U: Pt = .{ .x = 7, .ys = .{ 1, 2 } };
pub const main = fn(): i32 {
    const n = blk: { let p: Pt = .{ .x = 3, .ys = .{ 4, 5 } }; break :blk *x_of(&p) + *last(&p); };
    return n + comptime *x_of(&U);
};
)") == 15);
}

TEST_CASE("Binding an item that only a required interface has says how to") {
    const auto found{helpers::analysis_diagnostics(R"(
const Base = interface { Item: type; pub const n = fn(&self): i32; };
const More = interface : Base { pub const len = fn(&self): i32; };
const f = fn(t: impl More(Item = u8)): i32 { return t.len(); };
pub const main = fn(): i32 { return f(1); };
)")};
    REQUIRE(!found.errors.empty());
    CHECK(found.errors[0].get_error() == sema::error::DYN_UNBOUND_ASSOC);
    CHECK(found.errors[0].get_message() == "`More` has no associated type `Item` of its own; it is "
                                           "`Base`'s, which `More + Base(Item = ...)` binds");
}

TEST_CASE("A const's initializer may borrow a local of its own") {
    CHECK(helpers::compile_and_run(R"(
const Pt = struct { x: i32 };
const read = fn(p: &Pt): i32 { return p.x; };
pub const main = fn(): i32 {
    const n = blk: { let p: Pt = .{ .x = 7 }; break :blk read(&p); };
    const m = comptime blk: { let ps = [_]Pt{ .{ .x = 5 } }; break :blk read(&ps[0]); };
    return n + m;
};
)") == 12);
}

TEST_CASE("A parameter's type that calls its own function without end says so") {
    const auto type{GENERATE(as<std::string_view>{}, "[n](f(0, undefined))", "[f(n, 0)]u8")};
    CAPTURE(type);
    CHECK(helpers::raised(fmt::format("const f = fn(comptime n: usize, x: {}): usize {{ _ = &x; "
                                      "return n; }};\npub const g = f(0, undefined);\n",
                                      type),
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

TEST_CASE("An impl that depends on the impls of ever larger types says so") {
    // Through the interface it names, and through its `where` clause
    const std::string_view impl{GENERATE(
        "impl(T: type) Wrap(T).I for T { pub const get = fn(&self): i32 { return 1; }; }",
        "impl(T: type) (Wrap(T).nope) for T { pub const get = fn(&self): i32 { return 1; }; }",
        "impl(T: type) Get for T where Wrap(T): Get { "
        "pub const get = fn(&self): i32 { return 1; }; }")};
    CAPTURE(impl);
    CHECK(helpers::raised(fmt::format(R"(
const Get = interface {{ const get = fn(&self): i32; }};
const Wrap = fn(comptime T: type): type {{
    return struct {{
        x: T,
        pub const I = interface {{ const get = fn(&self): i32; }};
    }};
}};
{}
pub const f = fn(a: i32): i32 {{ return a.get(); }};
)",
                                      impl),
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

TEST_CASE("An impl may depend on itself for the types its target is made of") {
    CHECK(helpers::compile_and_run(R"(
const Box = fn(comptime T: type): type { return struct { x: T }; };
const Get = fn(comptime T: type): type {
    return interface {
        const Out: type;
        const get = fn(&self): T;
    };
};
impl Get(i32) for i32 {
    const Out = i32;
    pub const get = fn(&self): i32 { return *self; };
}
impl(T: type) Get(T.Out) for Box(T) {
    const Out = T.Out;
    pub const get = fn(&self): T.Out { return self.x.get(); };
}
pub const main = fn(): i32 {
    let a: Box(Box(Box(i32))) = .{ .x = .{ .x = .{ .x = 7 } } };
    return a.get();
};
)") == 7);
}

TEST_CASE("A bound that starts with a string literal is read like any other") {
    CHECK(helpers::raised("const w = fn(x: impl \"x\".Into(u64)): u64 { return x; };\n"
                          "pub const g = w(5u64);\n",
                          sema::error::TYPE_USED_AS_VALUE));
}

TEST_CASE("A `where` clause that calls its own function without end says so") {
    const auto item{GENERATE(as<std::string_view>{}, "u(T, n)", "u(T, n + 1)", "u([n]T, n)")};
    CAPTURE(item);
    CHECK(helpers::raised(
        fmt::format("const u = fn(comptime T: type, comptime n: usize): bool where ({}) {{ "
                    "return true; }};\npub const main = fn(): i32 {{ return if (u(i32, 1)) 1 else "
                    "0; }};\n",
                    item),
        sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

TEST_CASE("A type passed on through a run-time pack isn't known") {
    CHECK(helpers::raised("const outer = fn(rest...): i32 { return fn(xs...): i32 { _ = "
                          "xs.len; return 1; }(rest...); };\n"
                          "pub const main = fn(): i32 { return outer(i32); };\n",
                          sema::error::COMPILE_TIME_ONLY_VALUE));
}

TEST_CASE("A bound that names something missing in a module is reported, not read again") {
    const auto bound{GENERATE(as<std::string_view>{}, "m.Gone(Item = i32)", "m.Gone")};
    CAPTURE(bound);
    CHECK(
        helpers::raised(fmt::format("import \"m.gh\" as m;\n"
                                    "const total = fn(it: impl {}): i32 {{ _ = it; return 0; }};\n"
                                    "pub const main = fn(): i32 {{ return total(0); }};\n",
                                    bound),
                        sema::error::UNDECLARED_IDENTIFIER,
                        {{.path = "m.gh", .source = "pub const N = 1;\n"}}));
}

TEST_CASE("A constructor given a type in a pack keeps it apart from a value") {
    CHECK(helpers::raised("const Make = (fn(xs...): auto {})(interface {});\n"
                          "const S = struct {};\n"
                          "impl Make for S {}\n",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
