#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/analysis_run.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Function call type checking") {
    SECTION("Valid call with exact argument types succeeds") {
        helpers::expect_accepted(R"(
            const add = fn(a: i32, b: i32): i32 {
                return a + b;
            };
            const f = fn(): i32 {
                return add(10, 20);
            };
        )");
    }

    SECTION("Valid call with implicitly widened argument succeeds") {
        helpers::expect_accepted(R"(
            const take_u32 = fn(x: u32): u32 {
                return x;
            };
            const f = fn(b: u8): u32 {
                return take_u32(b);
            };
        )");
    }

    SECTION("Call with wrong argument count fails with ARITY_MISMATCH") {
        helpers::expect_diagnostics(
            R"(
            const add = fn(a: i32, b: i32): i32 {
                return a + b;
            };
            const f = fn(): i32 {
                return add(10);
            };
        )",
            sema::diagnostic{"Expected 2 arguments, found 1",
                             sema::error::ARITY_MISMATCH,
                             std::pair{5UZ, 23UZ}});
    }

    SECTION("Call with incompatible argument type fails with TYPE_MISMATCH") {
        helpers::expect_diagnostics(
            R"(
            const add = fn(a: i32, b: i32): i32 {
                return a + b;
            };
            const f = fn(): i32 {
                return add(10, true);
            };
        )",
            sema::diagnostic{"Argument 2 of type 'bool' is not assignable to parameter type 'i32' "
                             "in call to 'add' (conversion from 'bool' to 'i32' maps false/true to "
                             "0/1; use @intFromBool for an explicit conversion)",
                             sema::error::TYPE_MISMATCH,
                             std::pair{5UZ, 31UZ}});
    }

    SECTION("Valid call to extern function succeeds") {
        helpers::expect_accepted(R"(
            extern const puts: fn(s: ^u8): i32;
            const f = fn(msg: ^u8): i32 {
                return puts(msg);
            };
        )");
    }

    SECTION("Call to extern function with wrong argument type fails") {
        helpers::expect_diagnostics(
            R"(
            extern const puts: fn(s: ^u8): i32;
            const f = fn(): i32 {
                return puts(42);
            };
        )",
            sema::diagnostic{"Argument 1 of type 'comptime_int' is not assignable to parameter "
                             "type '^u8' in call to 'puts'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 28UZ}});
    }

    SECTION("Valid variadic function call with additional arguments succeeds") {
        helpers::expect_accepted(R"(
            const printf = fn(fmt: ^u8, ...): i32 {
                return 0;
            };
            const f = fn(msg: ^u8): i32 {
                return printf(msg, 1, 2, true);
            };
        )");
    }

    SECTION("Valid extern variadic function call succeeds") {
        helpers::expect_accepted(R"(
            extern const printf: fn(s: ^u8, ...): i32;
            const f = fn(msg: ^u8): i32 {
                return printf(msg, 42, 3.14);
            };
        )");
    }

    SECTION("Variadic function call with too few arguments fails with ARITY_MISMATCH") {
        helpers::expect_diagnostics(
            R"(
            extern const printf: fn(s: ^u8, ...): i32;
            const f = fn(): i32 {
                return printf();
            };
        )",
            sema::diagnostic{"Expected at least 1 arguments, found 0",
                             sema::error::ARITY_MISMATCH,
                             std::pair{3UZ, 23UZ}});
    }

    SECTION("Variadic function call with incompatible fixed argument fails") {
        helpers::expect_diagnostics(
            R"(
            extern const printf: fn(s: ^u8, ...): i32;
            const f = fn(): i32 {
                return printf(123, 456);
            };
        )",
            sema::diagnostic{"Argument 1 of type 'comptime_int' is not assignable to parameter "
                             "type '^u8' in call to 'printf'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 35UZ}});
    }

    SECTION("Valid C va builtins type check successfully") {
        helpers::expect_accepted(R"(
            const f = fn(ap: ^mut opaque, dest: ^mut opaque, ...): void {
                @cVaStart(ap);
                let val: i32 = @cVaArg(ap, i32);
                @cVaCopy(dest, ap);
                @cVaEnd(ap);
            };
        )");
    }

    SECTION("Indirect function pointer call succeeds") {
        helpers::expect_accepted(R"(
            const target = fn(x: i32): i32 {
                return x + 1;
            };
            const f = fn(): i32 {
                let mut fptr: ^fn(n: i32): i32 = target;
                return fptr(42);
            };
        )");
    }

    SECTION("Indirect function pointer call with wrong arity fails") {
        helpers::expect_diagnostics(
            R"(
            const target = fn(x: i32): i32 {
                return x + 1;
            };
            const f = fn(): i32 {
                let mut fptr: ^fn(n: i32): i32 = target;
                return fptr();
            };
        )",
            sema::diagnostic{"Expected 1 arguments, found 0",
                             sema::error::ARITY_MISMATCH,
                             std::pair{6UZ, 23UZ}});
    }

    SECTION("Passing array to slice parameter succeeds") {
        helpers::expect_accepted(R"(
            const sum = fn(s: []i32): i32 {
                return s[0];
            };
            const f = fn(): i32 {
                let arr: [3]i32 = [3]i32{1, 2, 3};
                return sum(arr);
            };
        )");
    }

    SECTION("Slice and pointer builtins type check successfully") {
        helpers::expect_accepted(R"(
            const f = fn(p: ^i32): void {
                let p2: ^i32 = @ptrFromInt(^i32, 0x1000UZ);
                let arr: [3]i32 = [3]i32{1, 2, 3};
                let p3: ^i32 = arr.ptr;
                let s: []i32 = @sliceFromPtr(p, 10UZ);
                @panic("error");
            };
        )");
    }

    SECTION("Extern union field selection type checks successfully") {
        helpers::expect_accepted(R"(
            const RawData = extern union {
                val: i32,
                raw: f64,
            };
            const f = fn(u: RawData): i32 {
                return u.val;
            };
        )");
    }

    SECTION("Packed extern struct type checks successfully") {
        helpers::expect_accepted(R"(
            const CPacked = extern packed struct {
                tag: u8,
                @[align(4)] data: i32,
            };
            const f = fn(p: CPacked): i32 {
                return p.data;
            };
        )");
    }
}

TEST_CASE("@setEvalRecursionLimit inside function scope succeeds") {
    helpers::expect_accepted(R"(
        pub const test_fn = fn(): void {
            @setEvalRecursionLimit(100);
        };
    )");
}

TEST_CASE("A plain function still satisfies a fn(T): U generic parameter") {
    helpers::expect_accepted(R"(
        const apply = fn(comptime T: type, val: T, func: fn(x: T): T): T {
            return func(val);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        const test_fn = fn(): i32 {
            return apply(i32, 5, double_it);
        };
    )");
}

TEST_CASE("A capturing closure satisfies a fn(T): U generic parameter") {
    helpers::expect_accepted(R"(
        const apply = fn(comptime T: type, val: T, func: fn(x: T): T): T {
            return func(val);
        };

        const test_fn = fn(): i32 {
            let mut offset: i32 = 10;
            let add_offset = fn(x: i32): i32 {
                return x + offset;
            };
            return apply(i32, 5, add_offset);
        };
    )");
}

TEST_CASE("A non-generic-looking function with a plain fn(...) parameter still accepts a closure") {
    helpers::expect_accepted(R"(
        const apply_once = fn(func: fn(n: i32): i32): i32 {
            return func(5);
        };

        const test_fn = fn(): i32 {
            let mut offset: i32 = 10;
            let add_offset = fn(x: i32): i32 {
                return x + offset;
            };
            return apply_once(add_offset);
        };
    )");
}

TEST_CASE("A non-generic-looking function with a plain fn(...) parameter still accepts a "
          "plain function") {
    helpers::expect_accepted(R"(
        const apply_once = fn(func: fn(n: i32): i32): i32 {
            return func(5);
        };

        const double_it = fn(x: i32): i32 {
            return x * 2;
        };

        const test_fn = fn(): i32 {
            return apply_once(double_it);
        };
    )");
}

TEST_CASE("Self parameters in non-structural types") {
    helpers::expect_diagnostics(
        "const foo = fn(&self): void {};",
        sema::diagnostic{"Self parameters may only be used inside member functions",
                         sema::error::ILLEGAL_SELF_PARAMETER,
                         std::pair{0UZ, 16UZ}});
}

TEST_CASE("Module-level globals are not implicit captures") {
    helpers::expect_accepted(R"(
        const GLOBAL: i32 = 0;
        const outer = fn(): void {
            let add = fn(x: i32): i32 {
                return x + GLOBAL;
            };
        };
    )");
}

TEST_CASE("A move fn may be returned even though it mutates a captured variable") {
    helpers::expect_accepted(R"(
        const outer = fn(): auto {
            let mut n: i32 = 10;
            return move fn(): i32 {
                n = n + 5;
                return n;
            };
        };
    )");
}

TEST_CASE("A closure with only value captures may be returned without move") {
    helpers::expect_accepted(R"(
        const outer = fn(n: i32): auto {
            return fn(): i32 {
                return n;
            };
        };
    )");
}

TEST_CASE("Returning a closure received as a generic parameter is not flagged as an escape") {
    helpers::expect_accepted(R"(
        const identity = fn(x: auto): auto {
            return x;
        };

        const outer = fn(): void {
            let mut n: i32 = 10;
            let add = fn(): i32 {
                n = n + 5;
                return n;
            };
            let same = identity(add);
        };
    )");
}

TEST_CASE("Two distinct non-capturing functions with the same signature share one type") {
    helpers::expect_accepted(R"(
        const double_it = fn(x: i32): i32 {
            return x * 2;
        };
        const square_it = fn(x: i32): i32 {
            return x * x;
        };
        const fns = [2]fn(n: i32): i32{double_it, square_it};
    )");
}

TEST_CASE("Declared function arity mismatch") {
    helpers::expect_diagnostics("const foo = fn(a: i32, b: i32): void {}; const bar = foo(1);",
                                sema::diagnostic{"Expected 2 arguments, found 1",
                                                 sema::error::ARITY_MISMATCH,
                                                 std::pair{0UZ, 53UZ}});
}

TEST_CASE("Non-callable expression") {
    helpers::expect_diagnostics(
        "const bar = 5; const foo = bar();",
        sema::diagnostic{"Expression of type 'comptime_int' is not callable",
                         sema::error::NON_CALLABLE_EXPRESSION,
                         std::pair{0UZ, 27UZ}});
}

TEST_CASE("An error collected in a generic body is reported, not only its failed instantiation") {
    const auto diags{helpers::resolve_diags(R"(
        const g = fn(comptime T: type, a: T): T {
            if (a > 0) { let a = a; }
            return a;
        };
        const x = g(i32, 1);
    )")};
    CHECK(diags.message_contains("Attempt to shadow identifier 'a'"));
}

namespace {

// The error codes analyzing `source` for `triple` reports
[[nodiscard]] auto codes_for(std::string_view source, std::string_view triple)
    -> std::vector<sema::error> {
    std::vector<sema::error> codes;
    for (const auto& d : helpers::analysis_diagnostics(source, {}, triple).errors) {
        codes.emplace_back(d.get_error());
    }
    return codes;
}

} // namespace

TEST_CASE("`.sysv` is rejected on a non-x86_64 target") {
    CHECK(codes_for("const f = fn() callconv(.sysv): void {};", "aarch64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.win64` is rejected on a non-x86_64 target") {
    CHECK(codes_for("const f = fn() callconv(.win64): void {};", "aarch64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.aapcs` is rejected on a non-arm target") {
    CHECK(codes_for("const f = fn() callconv(.aapcs): void {};", "x86_64-unknown-linux-gnu") ==
          std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("`.sysv` is accepted on an x86_64 target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.sysv): void {};", {}, "x86_64-unknown-linux-gnu");
}

TEST_CASE("`.aapcs` is accepted on an arm target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.aapcs): void {};", {}, "armv7-unknown-linux-gnueabihf");
}

TEST_CASE("`.c` is accepted on any target") {
    helpers::expect_accepted(
        "const f = fn() callconv(.c): void {};", {}, "aarch64-unknown-linux-gnu");
}

TEST_CASE("Calling a static function through a value is rejected") {
    CHECK(helpers::raised(R"(
        const S = struct { x: i32, pub const f = fn(): i32 { return 1; }; };
        const g = fn(): i32 { const s: S = .{ .x = 1 }; return s.f(); };
    )",
                          sema::error::NOT_A_METHOD));
}

TEST_CASE("Calling a field that holds no function is rejected") {
    CHECK(helpers::raised(R"(
        const S = struct { x: i32 };
        const g = fn(): i32 { let s: S = .{ .x = 1 }; return s.x(); };
    )",
                          sema::error::NON_CALLABLE_EXPRESSION));
}

TEST_CASE("A pack spreads into a method's or a type function's arguments") {
    const auto run{helpers::analyze_accepted(R"(
        const S = struct {
            base: i32,
            pub const add = fn(&self, a: i32, b: i32): i32 { return self.base + a + b; };
            pub const sum = fn(a: i32, b: i32): i32 { return a + b; };
        };
        const through_method = fn(xs...): i32 {
            const s: S = .{ .base = 10 };
            return s.add(xs...);
        };
        const through_type = fn(xs...): i32 { return S.sum(xs...); };
        const method = through_method(1, 2);
        const static = through_type(3, 4);
    )")};
    CHECK(run.int_value("method") == 13);
    CHECK(run.int_value("static") == 7);
}

TEST_CASE("A spread pack must match a method's parameters") {
    CHECK(helpers::raised(R"(
        const S = struct { pub const add = fn(&self, a: i32): i32 { return a; }; };
        const g = fn(xs...): i32 { const s: S = .{}; return s.add(xs...); };
        const x = g(1, 2);
    )",
                          sema::error::ARITY_MISMATCH));
}

TEST_CASE("Calling a member constant through a value says it isn't a function") {
    CHECK(helpers::raised(R"(
        const S = struct { pub const k: i32 = 3; };
        const f = fn(): i32 { const s: S = .{}; return s.k(); };
    )",
                          sema::error::NON_CALLABLE_EXPRESSION));
}

TEST_CASE("A `&mut self` method on a known constant at compile time is rejected as at runtime") {
    CHECK(helpers::raised(R"(
        const S = struct { x: i32, pub const bump = fn(&mut self): void { self.x += 1; }; };
        const t = fn(): i32 { const s: S = .{ .x = 1 }; s.bump(); return s.x; };
        const v = t();
    )",
                          sema::error::ILLEGAL_RVALUE_CAPTURE));
}

TEST_CASE("An untyped `.{ ... }` gives an `auto` parameter no type") {
    helpers::expect_diagnostics(
        "const g = fn(x: auto): i32 { return 1; }; const y = g(.{ 1, 2 });",
        sema::diagnostic{"an untyped `.{ ... }` gives an `auto` parameter no type to take; write "
                         "its type, as in `T{ ... }`",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 53UZ}});
}

} // namespace ghoti::tests
