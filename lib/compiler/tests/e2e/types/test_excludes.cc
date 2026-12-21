#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/target/options.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view NON_ZERO{
    "const N = struct { @[excludes(0)] value: u32, other: u32 = 0 };\n"};

struct rejected {
    std::string_view body;
    sema::error      code;
};

} // namespace

TEST_CASE("A union keeps its tag in the values a field excludes") {
    CHECK(helpers::compile_and_run_tests(R"(
        const Option = builtin.Option;
        const NonZero = struct { @[excludes(0)] value: u32 };
        const Percent = struct { @[excludes(101..=255)] value: u8 };
        const Signed = struct { @[excludes(0)] value: i8, tail: u8 = 0 };
        const Wide = struct { @[excludes(0)] value: u128 };
        const Top = fn(comptime T: type): type {
            return struct { @[excludes(0..=~@as(T, 0) / 2)] value: T };
        };
        const make = fn(x: u32): NonZero { return .{ .value = x }; };
        const NONE: Option(NonZero) = .none;
        const SOME: Option(NonZero) = .some(.{ .value = 9 });

        test "sizes" {
            @expect(@sizeOf(Option(NonZero)) == 4 and @alignOf(Option(NonZero)) == 4);
            @expect(@sizeOf(Option(Percent)) == 1);
            @expect(@sizeOf(Option(Option(Percent))) == 1);
            @expect(@sizeOf(Option(Signed)) == 2);
            @expect(@sizeOf(Option(Wide)) == 16);
            @expect(@sizeOf(Option(Top(u8))) == 1 and @sizeOf(Option(Top(u16))) == 2);
        }

        test "values" {
            let mut o: Option(NonZero) = .none;
            @expect(o.is_none() and NONE.is_none() and SOME.unwrap().value == 9);
            o = .some(make(7));
            @expect(o.unwrap().value == 7);
            let mut p: Percent = .{ .value = 100 };
            p.value -= 50;
            p.value += 1;
            @expect(p.value == 51);
            let r = &p.value;
            @expect(*r == 51);
            let mut s: Option(Signed) = .some(.{ .value = -1 });
            @expect(s.unwrap().value == -1);
            s = .none;
            @expect(s.is_none());
            let t: Top(u8) = .{ .value = 200 };
            @expect(t.value == 200);
        }
    )") == 0);
}

TEST_CASE("An excluded value known at compile time is an error wherever the field is written") {
    const auto c{GENERATE(
        rejected{"let n: N = .{ .value = 0 }; return @intCast(n.value);",
                 sema::error::VALUE_EXCLUDED},
        rejected{"let mut n: N = .{ .value = 1 }; n.value = 0; return 0;",
                 sema::error::VALUE_EXCLUDED},
        rejected{"let n: N = .{ .value = 1 }; let m = n with .{ .value = 0 }; "
                 "return @intCast(m.value);",
                 sema::error::VALUE_EXCLUDED},
        rejected{"let mut n: N = .{ .value = 1 }; let r = &mut n.value; *r = 2; return 0;",
                 sema::error::EXCLUDED_FIELD_ADDRESS},
        rejected{"let mut n: N = .{ .value = 1 }; let r = ^mut n.value; *r = 2; return 0;",
                 sema::error::EXCLUDED_FIELD_ADDRESS},
        rejected{"let mut n: N = .{ .value = 1 }; "
                 "match (n) { .{ .value = |&mut v|, .other = _ } => { *v = 2; } } return 0;",
                 sema::error::EXCLUDED_FIELD_ADDRESS},
        rejected{"let mut n: N = .{ .value = 1 }; n.value.zero(); return 0;",
                 sema::error::EXCLUDED_FIELD_ADDRESS})};
    CAPTURE(c.body);
    CHECK(helpers::raised(fmt::format(R"(
        {}
        const Zero = interface {{ pub const zero = fn(&mut self): void; }};
        impl Zero for u32 {{ pub const zero = fn(&mut self): void {{ *self = 0; }}; }}
        pub const main = fn(): i32 {{ {} }};
    )",
                                      NON_ZERO,
                                      c.body),
                          c.code));
}

TEST_CASE("A field that excludes values isn't borrowed at its caller's mutability") {
    CHECK(helpers::raised(std::string{NON_ZERO} + R"(
        const value_of = fn(n: &mut? N): &mut? u32 { return &mut? n.value; };
        pub const main = fn(): i32 {
            let mut n: N = .{ .value = 1 };
            *value_of(&mut n) = 2;
            return 0;
        };
    )",
                          sema::error::EXCLUDED_FIELD_ADDRESS));
}

TEST_CASE("An excluded value is refused in a default and in a compile-time evaluation") {
    CHECK(helpers::raised(R"(
        const N = struct { @[excludes(0)] value: u32 = 0 };
        pub const main = fn(): i32 { let n: N = .{}; return @intCast(n.value); };
    )",
                          sema::error::VALUE_EXCLUDED));
    CHECK(helpers::raised(std::string{NON_ZERO} + R"(
        const f = fn(): u32 { let mut n: N = .{ .value = 1 }; n.value -= 1; return n.value; };
        const X = f();
        pub const main = fn(): i32 { return @intCast(X); };
    )",
                          sema::error::VALUE_EXCLUDED));
}

TEST_CASE("`excludes` takes one integer or ascending range that fits an integer field") {
    const auto field{GENERATE(as<std::string_view>{},
                              "@[excludes(0)] value: bool",
                              "@[excludes(0)] value: f32",
                              "@[excludes(0..=256)] value: u8",
                              "@[excludes(-1)] value: u8",
                              "@[excludes(0..=255)] value: u8",
                              "@[excludes(5..=1)] value: u8",
                              "@[excludes(1..5)] value: u8",
                              "@[excludes(true)] value: u8",
                              "@[excludes(0)] value: u200")};
    CAPTURE(field);
    CHECK(helpers::raised(fmt::format(R"(
        const N = struct {{ {} }};
        pub const main = fn(): i32 {{ return @intCast(@sizeOf(N)); }};
    )",
                                      field),
                          sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("`excludes` is refused where a field's layout is fixed or it isn't a struct's field") {
    const auto source{GENERATE(as<std::string_view>{},
                               "const N = packed struct { @[excludes(0)] value: u8 };",
                               "const N = extern struct { @[excludes(0)] value: u8 };",
                               "const N = union(enum) { @[excludes(0)] value: u8, b: void };")};
    CAPTURE(source);
    CHECK(helpers::raised(
        fmt::format("{} pub const main = fn(): i32 {{ return @intCast(@sizeOf(N)); }};", source),
        sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("A write of an excluded field is checked at runtime only in safe builds") {
    codegen::llvm_scope scope;
    llvm::LLVMContext   context;

    const auto body{GENERATE(as<std::string_view>{},
                             "return .{ .value = x };",
                             "let mut n: N = .{ .value = 1 }; n.value = x; return n;",
                             "let mut n: N = .{ .value = 1 }; n.value -= x; return n;",
                             "let n: N = .{ .value = 1 }; return n with .{ .value = x };")};
    const bool safe{GENERATE(true, false)};
    CAPTURE(body, safe);
    auto ctx{helpers::checked_program(
        fmt::format("{} pub const f = fn(x: u32): N {{ {} }};", NON_ZERO, body))};
    ctx->sema_ctx.runtime_safety = safe;

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    CHECK(helpers::ir_text(*llvm_mod).contains("value excluded by field 'value'") == safe);
}

TEST_CASE("`@typeInfo` shows what a field excludes and `@Struct` keeps it") {
    CHECK(helpers::compile_and_run_tests(R"(
        const N = struct {
            @[excludes(-3..=-1)]
            value: i16,
            plain: u8 = 0,
        };
        const info = @typeInfo(N).@"struct";
        const Built = @Struct(info.fields, false, false, .none);

        test "reflection" {
            const e = info.fields[0].excludes.unwrap();
            @expect(e.first == -3 and e.last == -1);
            @expect(info.fields[1].excludes.is_none());
        }

        test "a built struct" {
            @expect(@sizeOf(builtin.Option(Built)) == @sizeOf(Built));
            const b: Built = .{ .value = 4 };
            const o: builtin.Option(Built) = .none;
            @expect(b.value == 4 and o.is_none());
        }
    )") == 0);
    CHECK(helpers::raised(R"(
        const N = struct { @[excludes(0)] value: u8 };
        const Built = @Struct(@typeInfo(N).@"struct".fields, false, false, .none);
        pub const main = fn(): i32 { let b: Built = .{ .value = 0 }; return @intCast(b.value); };
    )",
                          sema::error::VALUE_EXCLUDED));
}

} // namespace ghoti::tests
