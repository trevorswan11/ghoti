#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A success value wraps into Option and Result where the type is fixed (#1057)") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { bad };
        const parse = fn(n: i32): builtin.Result(u32, E) {
            if (n < 0) return .err(.bad);
            let v: u32 = @intCast(n);
            return v * 10;
        };
        const half = fn(n: i32): builtin.Option(i32) {
            if (@rem(n, 2) != 0) return .none;
            return @divExact(n, 2);
        };
        const untyped = fn(): builtin.Option(i32) { return 5; };
        const take = fn(o: builtin.Option(u8)): u8 {
            return match (o) { .some(|x|) => x, .none => 0 };
        };

        pub const main = fn(): i32 {
            let a: builtin.Option(i32) = 3;
            let small: u8 = 2;
            let b = match (parse(4)) { .ok(|v|) => v, .err => 0 };
            let c = match (half(8)) { .some(|x|) => x, .none => 0 };
            let d = match (untyped()) { .some(|x|) => x, .none => 0 };
            let e = take(7) + take(small);
            let f = match (a) { .some(|x|) => x, .none => 0 };
            return f + @as(i32, @intCast(b)) + c + d + e;
        };
    )") == 3 + 40 + 4 + 5 + 9);
}

TEST_CASE("Arms of an `if` or `match` wrap one by one, beside a variant") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let yes = true;
            let no = false;
            let a: builtin.Option(i32) = if (yes) 5 else .none;
            let b: builtin.Option(i32) = match (no) { true => 6, false => .none };
            let x = match (a) { .some(|v|) => v, .none => 0 };
            let y = match (b) { .some(|v|) => v, .none => 9 };
            return x + y;
        };
    )") == 14);
}

TEST_CASE("Wrapping is one level, success side only, and never between operands") {
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { let o: builtin.Option(builtin.Option(i32)) = 5; _ = o; "
        "return 0; };",
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("pub const main = fn(): i32 { let o: builtin.Option(i32) = .some(1); "
                          "if (o == 1) return 1; return 0; };",
                          sema::error::OPERATOR_TYPE_MISMATCH));
    // An `E` never wraps as `.err`, even where the success type couldn't take it
    CHECK(helpers::raised("const E = enum { bad };\n"
                          "pub const main = fn(): i32 { let r: builtin.Result(u8, E) = E.bad; _ "
                          "= r; return 0; };",
                          sema::error::TYPE_MISMATCH));

    const auto hint{helpers::type_check_diags(
        "pub const main = fn(): i32 { let o: builtin.Option(i32) = true; _ = o; return 0; };")};
    CHECK(hint.message_contains(
        "'Option(i32)' wraps a success value of 'i32', and 'bool' isn't one"));
}

TEST_CASE("A user type wraps its success values by implementing Wrappable") {
    CHECK(helpers::compile_and_run(R"(
        const Boxed = struct { v: i32 };
        impl builtin.Wrappable for Boxed {
            const Output = i32;
            pub const from_output = fn(v: i32): Boxed { return .{ .v = v + 1 }; };
        }
        const make = fn(): Boxed { return 41; };
        pub const main = fn(): i32 { return make().v; };
    )") == 42);
}

} // namespace ghoti::tests
