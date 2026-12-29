#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "codegen/llvm_scope.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

using sema::error;

namespace {

constexpr std::string_view SHAPES{R"(
const Shape = interface { pub const area = fn(&self): i32; };
const Sq = struct { side: i32 };
impl Shape for Sq { pub const area = fn(&self): i32 { return self.side * self.side; }; }
const pick = fn(null: bool, p: ^mut dyn Shape): ^mut dyn Shape { return if (null) nullptr else p; };
)"};

// Whether `check`, over the objects `s` and `t` and the pointers `p`, `q` and `none`, holds
[[nodiscard]] auto holds(std::string_view check) -> bool {
    return helpers::compile_and_run(fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut s: Sq = .{{ .side = 3 }};
            let mut t: Sq = .{{ .side = 4 }};
            let p = pick(false, ^mut s);
            let q = pick(false, ^mut t);
            let none = pick(true, ^mut s);
            _ = p; _ = q; _ = none;
            return if ({}) 7 else 1;
        }};)",
                                                SHAPES,
                                                check)) == 7;
}

} // namespace

TEST_CASE("A `^dyn I` compares with `nullptr` by its object") {
    CHECK(holds("p != nullptr and nullptr != p and !(p == nullptr)"));
    CHECK(holds("none == nullptr and !(none != nullptr)"));
    CHECK(holds("!none and !(!p)"));
    CHECK(holds("p"));
    CHECK(holds("@boolFromInt(p) and !@boolFromInt(none)"));
}

TEST_CASE("Two `^dyn I` are equal when they point at the same object") {
    CHECK(holds("p == p and p != q and !(p == q)"));
    CHECK(holds("p != none and none == none"));
}

TEST_CASE("A `^dyn I` casts to where its object is") {
    CHECK(holds("@intFromPtr(p) == @intFromPtr(^mut s) and @intFromPtr(none) == 0"));
    CHECK(holds("@ptrCast(^mut Sq, p) == ^mut s and @ptrCast(^mut Sq, q).side == 4"));
}

TEST_CASE("Constant `^dyn I`s compare by their object at compile time") {
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const g: Sq = .{{ .side = 3 }};
        const h: Sq = .{{ .side = 4 }};
        const d: ^dyn Shape = ^g;
        const e: ^dyn Shape = ^h;
        const n: ^dyn Shape = nullptr;
        const SAME = d == d and !(d != d);
        const APART = d != e and d != nullptr and n == nullptr and @boolFromInt(d);
        pub const main = fn(): i32 {{ return if (SAME and APART) 7 else 1; }};)",
                                               SHAPES)) == 7);
}

TEST_CASE("A global `^dyn I` starts as null") {
    const auto* binding{GENERATE("const", "let mut")};
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        {} g: ^mut dyn Shape = nullptr;
        pub const main = fn(): i32 {{ return if (g == nullptr) 7 else 1; }};)",
                                               SHAPES,
                                               binding)) == 7);
}

TEST_CASE("A `dyn I` has no size or alignment to ask for") {
    const auto* measure{GENERATE("@sizeOf", "@alignOf", "@bitSizeOf")};
    CHECK(helpers::raised(fmt::format("{}pub const n = {}(dyn Shape);", SHAPES, measure),
                          error::ILLEGAL_UNSIZED_TYPE));
}

TEST_CASE("`@refFromPtr` refers to what a `^dyn I` points to") {
    CHECK(holds("@refFromPtr(p).area() == 9 and @refFromPtr(q).area() == 16"));
}

TEST_CASE("A null `^dyn I` traps where it becomes a reference or is called through", "[.panic]") {
    const auto* use{GENERATE("@refFromPtr(p).area()", "p.area()")};
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut s: Sq = .{{ .side = 3 }};
            let p = pick(true, ^mut s);
            _ = {};
            return 0;
        }};)",
                                               SHAPES,
                                               use)) != 0);
}

TEST_CASE("runtime safety on: a call through a `^dyn I` is guarded, one through a `&dyn I` isn't") {
    const auto guarded{[](std::string_view param) {
        const codegen::llvm_scope scope;
        llvm::LLVMContext         context;
        auto                      ctx{helpers::checked_program(
            fmt::format("{}pub const f = fn(d: {}): i32 {{ return d.area(); }};\n",
                        "const Shape = interface { pub const area = fn(&self): i32; };\n",
                        param))};
        const auto                llvm_mod{
            UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
        return helpers::ir_text(*llvm_mod).contains("dereference of null pointer");
    }};
    CHECK(guarded("^dyn Shape"));
    CHECK_FALSE(guarded("&dyn Shape"));
}

TEST_CASE("A pointer with no vtable can't be cast to a `^dyn I`") {
    const auto* cast{GENERATE("@ptrCast", "@alignCast")};
    CHECK(helpers::raised(
        fmt::format(
            "{}pub const f = fn(p: ^mut Sq): void {{ _ = {}(^mut dyn Shape, p); }};", SHAPES, cast),
        error::TYPE_MISMATCH));
    // One that has it may become read-only
    helpers::expect_accepted(fmt::format(
        "{}pub const f = fn(p: ^mut dyn Shape): ^dyn Shape {{ return @ptrCast(^dyn Shape, p); }};",
        SHAPES));
}

TEST_CASE("Dropping in place what is behind an `opaque` is an error, and behind a `dyn` is not") {
    const auto dropping{[](std::string_view type) {
        return fmt::format(
            "{}pub const f = fn(p: &mut {}): void {{ builtin.mem_drop_in_place(p); }};",
            SHAPES,
            type);
    }};
    CHECK(helpers::raised(dropping("opaque"), error::COMPILE_ERROR_REACHED));
    helpers::expect_accepted(dropping("dyn Shape"));
}

TEST_CASE("An interface's default method drops the object behind a `dyn` in place") {
    CHECK(helpers::compile_and_run(R"(
        let mut LOG: i32 = 0;
        const Shape = interface {
            pub const release = fn(&mut self): void { builtin.mem_drop_in_place(self); };
        };
        const Plain = struct { side: i32 };
        impl Shape for Plain {}
        const Tag = struct { id: i32 };
        impl builtin.Drop for Tag {
            pub const drop = fn(&mut self): void { LOG = LOG * 10 + self.id; };
        }
        const Held = struct { tag: Tag };
        impl Shape for Held {}

        pub const main = fn(): i32 {
            let mut plain: Plain = .{ .side = 1 };
            let mut held: Held = .{ .tag = .{ .id = 7 } };
            let a: ^mut dyn Shape = ^mut plain;
            let b: ^mut dyn Shape = ^mut held;
            a.release();
            b.release();
            builtin.mem_forget(move held);
            return LOG;
        };
    )") == 7);
}

} // namespace ghoti::tests
