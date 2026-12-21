#include <chrono>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/parser.hh"
#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

// Crashes and hangs the discovery pass found; each must now be a clean diagnostic or run
namespace ghoti::tests {

namespace {

[[nodiscard]] auto nested_calls(usize depth, std::string_view innermost) -> std::string {
    std::string out{
        "const f = fn(a: i32): i32 { return a; };\npub const main = fn(): i32 { return "};
    for (usize i{0}; i < depth; ++i) { out += "f("; }
    out += innermost;
    for (usize i{0}; i < depth; ++i) { out += ")"; }
    return out + "; };\n";
}

[[nodiscard]] auto parse_fails(std::string_view source) -> bool {
    ast::parser    parser{source};
    ghoti::arena   arena;
    ast::AST       ast;
    return !parser.consume(ast, arena).empty();
}

} // namespace

TEST_CASE("A syntax error deep in nested call arguments is reported without backtracking (#574)") {
    const auto start{std::chrono::steady_clock::now()};
    CHECK(parse_fails(nested_calls(24, "1 + ")));
    CHECK(parse_fails(nested_calls(600, "1")));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{10});
}

TEST_CASE("A type constructor nesting itself is reported, not a stack overflow (#568)") {
    CHECK(helpers::raised(R"(
        const W = fn(comptime T: type): type { return struct { v: W(W(T)) }; };
        pub const main = fn(): i32 { let a: W(i32) = undefined; return @sizeOf(@TypeOf(a.v.v)); };
    )",
                          sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("An instance making a new instance without end is reported, not a hang (#569)") {
    CHECK(helpers::raised(R"(
        const f = fn(comptime n: usize, x: [n]u8): usize { return f(n + 1, undefined); };
        pub const main = fn(): i32 { return @intCast(f(0, undefined)); };
    )",
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
    CHECK(helpers::raised(R"(
        const f = fn(comptime n: usize): usize { return if (n > 1000000) 0 else f(n + 1); };
        pub const main = fn(): i32 { return @intCast(f(0)); };
    )",
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
    CHECK(helpers::compile_and_run(R"(
        const f = fn(comptime n: usize): usize { return if (n == 0) 0 else 1 + f(n - 1); };
        pub const main = fn(): i32 { return @intCast(f(40)); };
    )") == 40);
}

TEST_CASE("An incomplete impl coerced to `dyn` reports its missing method (#570)") {
    CHECK(helpers::raised(R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Box = struct { w: i32 };
        impl Shape for Box { }
        pub const main = fn(): i32 { let b = Box{ .w = 1 }; let d: &dyn Shape = &b; _ = d; return 7; };
    )",
                          sema::error::MISSING_IMPL_METHOD));
}

TEST_CASE("A slice pattern binding the whole value lowers its arm in order (#571)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]i32{ 1, 2, 3 };
            let s: []i32 = a[..];
            return match (s) { .{ .len = 0 } => 1, .{ .len = 1.. } |w| => @intCast(w.len + 4) };
        };
    )") == 7);
}

TEST_CASE("Slicing an array of `void` needs no element storage (#572)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: [4]void = undefined;
            let s = a[0..3];
            return if (s.len == 3) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("Two declarations exporting one symbol are reported (#573)") {
    CHECK(helpers::raised(R"(
        export("dup_sym") const a = fn(): i32 { return 0; };
        export("dup_sym") const b = fn(): i32 { return 1; };
        pub const main = fn(): i32 { return a() + b() - 1; };
    )",
                          sema::error::DUPLICATE_SYMBOL));
    CHECK(helpers::raised(R"(
        export("dup_data") let mut a: i32 = 0;
        export("dup_data") let mut b: i32 = 1;
        pub const main = fn(): i32 { return a + b; };
    )",
                          sema::error::DUPLICATE_SYMBOL));
}

TEST_CASE("A local type's method may share its name with a module-level type's") {
    CHECK(helpers::compile_and_run(R"(
        const A = struct {
            x: i32,
            pub const sum = fn(&self): i32 { return self.x; };
        };
        pub const main = fn(): i32 {
            const B = struct {
                y: i32,
                pub const sum = fn(&self): i32 { return self.y + 1; };
            };
            let a = A{ .x = 1 };
            let b = B{ .y = 1 };
            return a.sum() + b.sum();
        };
    )") == 3);
}

TEST_CASE("A raised eval recursion limit stays within the compiler's stack (#575)") {
    CHECK(helpers::raised(R"(
        const f = fn(n: u32): u32 { return if (n == 0) 0 else 1 + f(n - 1); };
        pub const main = fn(): i32 {
            @setEvalRecursionLimit(200000);
            const X = f(100000);
            return if (X == 100000) 0 else 1;
        };
    )",
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

} // namespace ghoti::tests
