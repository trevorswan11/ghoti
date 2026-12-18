#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/string.hh>

#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/module.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// In memory: `make` by ghoti's convention, `make_c` by the Windows C ABI; `small_c` in registers
constexpr std::string_view PROGRAM{R"(
    const P = struct { a: [8]i64, b: i64 };
    const S24 = extern struct { a: i64, b: i64, c: i64 };
    const S8 = extern struct { a: i32, b: i32 };
    pub const make = fn(x: i64): P { return .{ .a = @splat(x), .b = x }; };
    pub const make_c = fn(x: i64) callconv(.c): S24 { return .{ .a = x, .b = x, .c = x }; };
    pub const small_c = fn(x: i32) callconv(.c): S8 { return .{ .a = x, .b = x + 1 }; };
    pub const use = fn(x: i64): i64 {
        let p = make(x);
        return p.b;
    };
    pub const use_c = fn(x: i64): i64 {
        let s = make_c(x);
        return s.c;
    };
    pub const use_small = fn(x: i32): i32 {
        let s = small_c(x);
        return s.b;
    };
)"};

[[nodiscard]] auto ir_for(std::string_view triple, bool placed) -> std::string {
    auto                             ctx{helpers::program(PROGRAM, {}, triple)};
    const codegen::target_options    target_opts{.triple_str = std::string{triple},
                                                 .level      = codegen::opt_level::O0};
    const codegen::optimizer_options opt_opts{.level = codegen::opt_level::O0};
    return UNWRAP(helpers::emit_library_text(
        *ctx, target_opts, opt_opts, false, true, [&](gir::module_t& mod) {
            if (!placed) { return; }
            for (const auto name : {"use", "use_c", "use_small"}) {
                helpers::place_call_by_hand(helpers::function_named(mod, name));
            }
            for (const auto name : {"make", "make_c", "small_c"}) {
                helpers::place_result_by_hand(helpers::function_named(mod, name));
            }
        }));
}

// The body of the function `name`, from its `define` to the closing brace
[[nodiscard]] auto body_of(std::string_view ir, std::string_view name) -> std::string {
    const auto wanted{fmt::format("@{}(", name)};
    for (usize at{ir.find(wanted)}; at != std::string_view::npos; at = ir.find(wanted, at + 1)) {
        const auto start{ir.rfind('\n', at) + 1};
        if (!stdx::string::substr(ir, start, at - start).starts_with("define")) { continue; }
        return std::string{stdx::string::substr(ir, start, ir.find("\n}", at) - start)};
    }
    FAIL("no definition of " << name);
    return {};
}

[[nodiscard]] auto copies_in(std::string_view body) -> usize {
    usize count{0};
    for (usize at{body.find("llvm.memcpy")}; at != std::string_view::npos;
         at = body.find("llvm.memcpy", at + 1)) {
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE(
    "a placed call passes its slot as the result pointer, and a result slot is that pointer") {
    const auto triple{"x86_64-pc-windows-msvc"};
    const auto unplaced{ir_for(triple, false)};
    const auto placed{ir_for(triple, true)};

    // Sema's copies: a temporary per call, then a copy into the local
    CHECK(copies_in(body_of(unplaced, "use")) > 0);
    CHECK(copies_in(body_of(unplaced, "make")) > 0);

    // Placed, the caller's local is the result pointer, and the callee writes through its own
    for (const auto name : {"use", "make", "use_c", "make_c"}) {
        CAPTURE(name);
        CHECK(copies_in(body_of(placed, name)) == 0);
        CHECK_FALSE(body_of(placed, name).contains("agg.tmp"));
        CHECK_FALSE(body_of(placed, name).contains("abi.tmp"));
    }
    CHECK(body_of(placed, "use").contains("sret(%"));
    CHECK_FALSE(body_of(placed, "make").contains("%result = alloca"));

    // A result returned in registers is stored into the slot as before
    CHECK(body_of(placed, "use_small").contains("store "));
    CHECK(body_of(placed, "small_c").contains("%result = alloca"));
}

TEST_CASE("placed calls and result slots give the same values") {
    constexpr std::string_view source{R"(
        const P = struct { a: [8]i64, b: i64 };
        const S24 = extern struct { a: i64, b: i64, c: i64 };
        const S8 = extern struct { a: i32, b: i32 };
        const make = fn(x: i64): P { return .{ .a = @splat(x), .b = x + 1 }; };
        const make_c = fn(x: i64) callconv(.c): S24 { return .{ .a = x, .b = x, .c = x + 2 }; };
        const small_c = fn(x: i32) callconv(.c): S8 { return .{ .a = x, .b = x + 3 }; };
        const use = fn(x: i64): i64 {
            let p = make(x);
            return p.b + p.a[7];
        };
        const use_c = fn(x: i64): i64 {
            let s = make_c(x);
            return s.c;
        };
        const use_small = fn(x: i32): i32 {
            let s = small_c(x);
            return s.b;
        };
        pub const main = fn(): i32 {
            return @intCast(i32, use(10) + use_c(20)) + use_small(30); // 21 + 22 + 33
        };
    )"};
    CHECK(helpers::compile_and_run_edited(source, [](gir::module_t& mod, sema::context&) {
              for (const auto name : {"use", "use_c", "use_small"}) {
                  helpers::place_call_by_hand(helpers::function_named(mod, name));
              }
              for (const auto name : {"make", "make_c", "small_c"}) {
                  helpers::place_result_by_hand(helpers::function_named(mod, name));
              }
          }) == 21 + 22 + 33);
}

} // namespace ghoti::tests
