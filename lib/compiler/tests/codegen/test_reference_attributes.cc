#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The textual IR of `source` built as a library for `triple`, unoptimized
[[nodiscard]] auto ir_for(std::string_view source, std::string_view triple) -> std::string {
    auto                             ctx{helpers::program(source, {}, triple)};
    const target::target_options     target_opts{.triple_str = std::string{triple},
                                                 .level      = target::opt_level::O0};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O0};
    return UNWRAP(helpers::emit_library_text(*ctx, target_opts, opt_opts, false));
}

// The `define` line of `name`
[[nodiscard]] auto define_of(std::string_view ir, std::string_view name) -> std::string {
    const auto at{ir.find(fmt::format(" @{}(", name))};
    REQUIRE(at != std::string_view::npos);
    const auto start{ir.rfind('\n', at) + 1};
    return std::string{stdx::string::substr(ir, start, ir.find('\n', at) - start)};
}

} // namespace

TEST_CASE("a reference parameter or result is nonnull and aligned to its referent") {
    const auto ir{ir_for(R"(
        pub const by_ref = fn(a: &i32, b: &mut i64): bool { *b += 1; return *a < 0; };
        pub const pick = fn(a: &i64, b: &i64): &i64 { return if (*a < *b) a else b; };
        pub const by_ptr = fn(p: ^i32): i32 { return *p; };
    )",
                         "aarch64-apple-macos")};

    const auto by_ref{define_of(ir, "by_ref")};
    CHECK(by_ref.contains("ptr nonnull align 4 %a"));
    CHECK(by_ref.contains("ptr nonnull align 8 %b"));
    // A referent may be freed during the call, which no borrow checker rules out
    CHECK_FALSE(by_ref.contains("dereferenceable"));

    CHECK(define_of(ir, "pick").contains("nonnull align 8 ptr @pick("));

    // A pointer may be null
    CHECK_FALSE(define_of(ir, "by_ptr").contains("nonnull"));
}

TEST_CASE("a large by-value aggregate arrives as its caller's private copy") {
    constexpr std::string_view source{R"(
        const S24 = extern struct { a: i64, b: i64, c: i64 };
        const H = struct { xs: [40]i64, tag: i64 };
        pub const take = fn(h: H, small: u8): i64 { return h.tag + @as(i64, small); };
        pub const take_c = fn(s: S24) callconv(.c): i64 { return s.a; };
    )"};

    // Past the size Ghoti passes directly, on any target
    const auto apple{ir_for(source, "aarch64-apple-macos")};
    const auto take{define_of(apple, "take")};
    CHECK(take.contains("ptr noalias nonnull align 8 dereferenceable(328) %h"));
    CHECK(take.contains("i8 zeroext %small"));

    // Through a C ABI that passes it by pointer
    const auto windows{ir_for(source, "x86_64-pc-windows-msvc")};
    CHECK(define_of(windows, "take_c").contains("ptr noalias nonnull align 8 dereferenceable(24)"));
}

TEST_CASE("a result slot is reachable only through the callee, and writable to its last byte") {
    constexpr std::string_view source{R"(
        const S24 = extern struct { a: i64, b: i64, c: i64 };
        const H = struct { xs: [40]i64, tag: i64 };
        pub const give = fn(tag: i64): H {
            let mut h: H = .{ .xs = undefined, .tag = 0 };
            h.tag = tag;
            return h;
        };
        pub const give_c = fn(a: i64) callconv(.c): S24 { return .{ .a = a, .b = 0, .c = 0 }; };
        pub const take = fn(): i64 { return give(3).tag + give_c(4).a; };
    )"};

    // The definition and each call pass the slot with every attribute
    const auto full_srets{[](std::string_view ir, std::string_view name, std::string_view size) {
        usize found{0};
        for (usize start{0}; start < ir.size();) {
            const auto next{std::min(ir.find('\n', start), ir.size())};
            const auto line{stdx::string::substr(ir, start, next - start)};
            start = next + 1;
            if (!line.contains(fmt::format("@{}(", name)) || !line.contains("sret(")) { continue; }
            const auto at{line.find("ptr dead_on_unwind")};
            REQUIRE(at != std::string_view::npos);
            const auto close{line.find(')', line.find("sret("))};
            CHECK(stdx::string::substr(line, at, line.find("sret(") - at + 5) ==
                  "ptr dead_on_unwind noalias writable sret(");
            CHECK(stdx::string::substr(line, close)
                      .starts_with(fmt::format(") align 8 dereferenceable({})", size)));
            ++found;
        }
        return found;
    }};

    // Ghoti's own convention returns any aggregate through memory
    CHECK(full_srets(ir_for(source, "aarch64-apple-macos"), "give", "328") == 2);
    // As does a C ABI that returns this one in memory
    CHECK(full_srets(ir_for(source, "x86_64-pc-windows-msvc"), "give_c", "24") == 2);
}

TEST_CASE("a zero-sized aggregate of many elements is passed by pointer") {
    const auto ir{ir_for(R"(
        pub const take = fn(x: [2147483648]u0, y: i32): i32 { _ = x; return y; };
        pub const few = fn(x: [3]u0, y: i32): i32 { _ = x; return y; };
    )",
                         "x86_64-unknown-linux-gnu")};
    CHECK(define_of(ir, "take").contains("ptr noalias nonnull align 1 %x"));
    CHECK(define_of(ir, "few").contains("[3 x {}] %x"));
}

TEST_CASE("a `&dyn I` parameter is a fat value with no pointer attributes") {
    const auto ir{ir_for(R"(
        const Named = interface { const name = fn(&self): i32; };
        pub const size = fn(xs: &[]i32): usize { return xs.len; };
        pub const call = fn(n: &dyn Named): i32 { return n.name(); };
    )",
                         "x86_64-unknown-linux-gnu")};
    // A reference to a slice still points at it
    CHECK(define_of(ir, "size").contains("nonnull"));
    CHECK_FALSE(define_of(ir, "call").contains("nonnull"));
}

TEST_CASE("a function C never calls uses fastcc, and one C may call keeps C's convention") {
    const auto ir{ir_for(R"(
        const P = struct { a: i64, b: i64, c: i64 };
        pub const own = fn(p: P): i64 { return p.a + p.c; };
        pub const for_c = fn(p: P) callconv(.c): i64 { return p.b; };
        export const exported = fn(x: i64): i64 { return x; };
        pub const run = fn(p: P): i64 { return own(p) + for_c(p); };
    )",
                         "x86_64-unknown-linux-gnu")};

    // Its aggregate is passed behind one pointer, not split the way the SysV C ABI would
    CHECK(define_of(ir, "own").contains("fastcc i64 @own(ptr noalias nonnull"));
    CHECK_FALSE(define_of(ir, "for_c").contains("fastcc"));
    CHECK_FALSE(define_of(ir, "exported").contains("fastcc"));
    CHECK(ir.contains("call fastcc i64 @own("));
    CHECK_FALSE(ir.contains("call fastcc i64 @for_c("));
}

TEST_CASE("ghoti's own convention keeps every aggregate in memory") {
    const auto ir{ir_for(R"(
        const P = struct { a: i64, b: i64, c: i64 };
        pub const len = fn(xs: []u8): usize { return xs.len; };
        pub const make = fn(a: i64): P { return .{ .a = a, .b = 2, .c = 3 }; };
        pub const tail = fn(xs: []u8): []u8 { return xs[1..]; };
        pub const last = fn(p: P): i64 { return p.c; };
        pub const run = fn(xs: []u8): i64 { return last(make(@intCast(i64, len(tail(xs))))); };
    )",
                         "x86_64-unknown-linux-gnu")};

    // Two scalars arrive as themselves, where a register each holds them
    CHECK(define_of(ir, "len").contains("fastcc i64 @len(ptr %"));
    CHECK(define_of(ir, "len").contains(", i64 %"));
    // Anything larger arrives behind a pointer to the caller's copy
    CHECK(define_of(ir, "last").contains("fastcc i64 @last(ptr noalias nonnull"));
    // and every aggregate result is written through a slot the caller owns
    CHECK(define_of(ir, "make")
              .contains("fastcc void @make(ptr dead_on_unwind noalias writable sret("));
    CHECK(
        define_of(ir, "tail")
            .contains("fastcc void @tail(ptr dead_on_unwind noalias writable sret({ ptr, i64 })"));

    // No aggregate is loaded, stored or built as one value, which fast instruction selection needs
    CHECK_FALSE(ir.contains("insertvalue"));
    CHECK_FALSE(ir.contains("= load { ptr, i64 }"));
    CHECK_FALSE(ir.contains("store { ptr, i64 }"));
    CHECK_FALSE(ir.contains("= load %"));
    CHECK_FALSE(ir.contains("memcpy"));
}

} // namespace ghoti::tests
