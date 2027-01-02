#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("a C-variadic ghoti function reads every variadic slot in order") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };

        pub const main = fn(): i32 {
            return sum(5, 1, 2, 4, 8, 16);
        };
    )") == 31);
}

TEST_CASE("variadic arguments undergo C's default argument promotions") {
    CHECK(helpers::compile_and_run(R"(
        const sum_ints = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };

        const sum_floats = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: f64 = 0.0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, f64); }
            @cVaEnd(ap);
            return @intFromFloat(i32, total);
        };

        pub const main = fn(): i32 {
            let ints = sum_ints(3, @as(u8, 200), @as(i8, -1), 3);
            let floats = sum_floats(2, @as(f32, 1.5), @as(f64, 2.5));
            return ints + floats;
        };
    )") == 206);
}

TEST_CASE("A C-variadic call is never folded at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): i1 { return 0; };
        pub const main = fn(): i32 {
            let x: i32 = sum(1, 2);
            return x + 3;
        };
    )") == 3);
}

TEST_CASE("A va_list is handed on as 'c_va_list', the way C passes one") {
    CHECK(helpers::compile_and_run(R"(
        // What C's `vsum(int n, va_list ap)` is, reading through the list it was given
        const vsum = fn(n: c_int, ap: c_va_list) callconv(.c): c_int {
            let mut given = ap;
            let list: ^mut builtin.VaList =
                if comptime (c_va_list == ^mut builtin.VaList) given else ^mut given;
            let mut total: c_int = 0;
            let mut i: c_int = 0;
            while (i < n) : (i += 1) { total += @cVaArg(list, c_int); }
            return total;
        };

        const sum = fn(n: c_int, ...): c_int {
            let mut list: builtin.VaList = undefined;
            @cVaStart(^mut list);
            let total = vsum(n, if comptime (c_va_list == ^mut builtin.VaList) ^mut list else list);
            @cVaEnd(^mut list);
            return total;
        };

        pub const main = fn(): i32 { return sum(4, 1, 2, 3, 36); };
    )") == 42);
}

TEST_CASE("The va builtins take only the target's va_list storage") {
    // Storage sized by hand was a guess at the target's `va_list`
    CHECK(helpers::raised(R"(
        const f = fn(n: i32, ...): void {
            let mut storage: [4]usize = undefined;
            @cVaStart(@ptrCast(^mut opaque, ^mut storage));
        };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const f = fn(ap: ^builtin.VaList, ...): i32 { return @cVaArg(ap, i32); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("C va builtins reject misuse instead of miscompiling") {
    CHECK(helpers::raised(R"(
        const f = fn(n: i32, ...): void { @cVaStart(n); };
    )",
                          sema::error::TYPE_MISMATCH));

    helpers::expect_compile_error(R"(
        const f = fn(n: i32): i32 {
            let mut list: builtin.VaList = undefined;
            @cVaStart(^mut list);
            return n;
        };
        pub const main = fn(): i32 { return f(1); };
    )");
}

TEST_CASE("a C-variadic function can infer its result, be a method and capture") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): auto {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: i32 = 0;
            for (0..n) |_| { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };
        const Counter = struct {
            base: i32,
            pub const plus = fn(self, n: i32, ...): auto {
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                let second = @cVaArg(ap, i32);
                @cVaEnd(ap);
                return self.base + n + first * second;
            };
        };
        pub const main = fn(): i32 {
            let k: i32 = 4;
            let inferred = fn(n: i32, ...): auto |k| {
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                @cVaEnd(ap);
                return n + k + first;
            };
            let written = fn(n: i32, ...): i32 |k| {
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                @cVaEnd(ap);
                return n + k + first;
            };
            let counter = Counter{ .base = 1 };
            return sum(3, 1, 2, 3) + inferred(1, 2, 3) + written(1, 9) + counter.plus(2, 5, 6);
        };
    )") == 60);
}

TEST_CASE("a tracked C-variadic function takes its caller's place before the extra arguments") {
    CHECK(helpers::compile_and_run(R"(
        @[track_caller]
        const plain = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let first = @cVaArg(ap, i32);
            @cVaEnd(ap);
            return if (@src().line == 33) n + first else 100;
        };
        const Counter = struct {
            base: i32,
            @[track_caller]
            pub const plus = fn(self, n: i32, ...): i32 {
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                @cVaEnd(ap);
                return if (@src().line == 34) self.base + n + first else 100;
            };
        };
        pub const main = fn(): i32 {
            let k: i32 = 4;
            let closure = @[track_caller] fn(n: i32, ...): i32 |k| {
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                @cVaEnd(ap);
                return if (@src().line == 35) n + first + k else 100;
            };
            return plain(1, 2) +
                Counter{ .base = 3 }.plus(4, 5) +
                closure(6, 7);
        };
    )") == 32);
}

TEST_CASE("an interface's C-variadic method takes extra arguments, through `dyn` too") {
    constexpr std::string_view ADDS{R"(
        const Adds = interface { const add = fn(&self, n: i32, ...): i32; };
        const Base = struct { at: i32 };
        impl Adds for Base {
            const add = fn(&self, n: i32, ...): i32 {
                if (n == 0) { return self.at; }
                let mut list: builtin.VaList = undefined;
                let ap = ^mut list;
                @cVaStart(ap);
                let first = @cVaArg(ap, i32);
                let second = @cVaArg(ap, f64);
                @cVaEnd(ap);
                return self.at + n + first + @intFromFloat(i32, second);
            };
        }
    )"};
    const auto with{[&](std::string_view rest) { return fmt::format("{}{}", ADDS, rest); }};
    CHECK(helpers::compile_and_run(with(R"(
        const through = fn(x: &dyn Adds): i32 { return x.add(1, 5, 2.0) + x.add(0); };
        pub const main = fn(): i32 {
            let base = Base{ .at = 2 };
            return base.add(1, 3, 4.0) * 10 + Adds.add(base, 1, 0, 0.0) + through(&base);
        };
    )")) == 115);

    // A call with no extra arguments still goes through the signature that takes them
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(
        with("pub const through = fn(x: &dyn Adds): i32 { return x.add(0); };"))};
    const auto        llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    const auto        ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("call i32 (ptr, i32, ...) %"));
    CHECK(helpers::raised(with("pub const f = fn(x: &dyn Adds): i32 { return x.add(); };"),
                          sema::error::ARITY_MISMATCH));
}

// `sum` adds as many `i32` extras as its first argument says
constexpr std::string_view SUM{R"(
    const added = fn(ap: ^mut builtin.VaList, count: i32): i32 {
        let mut total: i32 = 0;
        for (0..count) |_| { total += @cVaArg(ap, i32); }
        return total;
    };
    const sum = fn(count: i32, ...): i32 {
        let mut list: builtin.VaList = undefined;
        @cVaStart(^mut list);
        defer @cVaEnd(^mut list);
        return added(^mut list, count);
    };
)"};

TEST_CASE("a pack or a tuple is spread into a C-variadic call") {
    const auto with{[&](std::string_view rest) { return fmt::format("{}{}", SUM, rest); }};

    SECTION("a plain function, with packs of every length") {
        CHECK(helpers::compile_and_run(with(R"(
            const pass = fn(count: i32, rest: auto...): i32 { return sum(count, rest...); };
            const after = fn(rest: auto...): i32 { return sum(3, 40i32, rest...); };
            pub const main = fn(): i32 {
                let pair = .{ 5i32, 6i32 };
                return pass(0) + pass(1, 1i32) + pass(3, 2i32, 3i32, 4i32) +
                    after(7i32, 8i32) + sum(2, pair...);
            };
        )")) == 76);
    }

    SECTION("the spread also fills the fixed parameters") {
        CHECK(helpers::compile_and_run(with(R"(
            const pass = fn(all: auto...): i32 { return sum(all...); };
            pub const main = fn(): i32 { return pass(0) + pass(2, 20i32, 22i32); };
        )")) == 42);
        CHECK(helpers::raised(with(R"(
            const pass = fn(all: auto...): i32 { return sum(all...); };
            pub const f = fn(): i32 { return pass(); };
        )"),
                              sema::error::ARITY_MISMATCH));
    }

    SECTION("a method, a closure and a tracked function") {
        CHECK(helpers::compile_and_run(with(R"(
            const Base = struct {
                at: i32,
                pub const plus = fn(self, count: i32, ...): i32 {
                    let mut list: builtin.VaList = undefined;
                    @cVaStart(^mut list);
                    defer @cVaEnd(^mut list);
                    return self.at + added(^mut list, count);
                };
            };
            @[track_caller]
            const tracked = fn(count: i32, ...): i32 {
                let mut list: builtin.VaList = undefined;
                @cVaStart(^mut list);
                defer @cVaEnd(^mut list);
                return if (@src().line == 40) added(^mut list, count) else 100;
            };
            const all = fn(rest: auto...): i32 {
                let k: i32 = 10;
                let closure = fn(count: i32, ...): i32 |k| {
                    let mut list: builtin.VaList = undefined;
                    @cVaStart(^mut list);
                    defer @cVaEnd(^mut list);
                    return k + added(^mut list, count);
                };
                let base = Base{ .at = 20 };
                return base.plus(2, rest...) + Base.plus(base, 2, rest...) + closure(2, rest...) +
                    tracked(2, rest...);
            };
            pub const main = fn(): i32 { return all(1i32, 2i32); };
        )")) == 62);
    }

    SECTION("small values are promoted as they are when written out") {
        CHECK(helpers::compile_and_run(R"(
            const read = fn(n: i32, ...): i32 {
                let mut list: builtin.VaList = undefined;
                @cVaStart(^mut list);
                defer @cVaEnd(^mut list);
                let small = @cVaArg(^mut list, i32);
                return n + small + @intFromFloat(i32, @cVaArg(^mut list, f64));
            };
            const pass = fn(rest: auto...): i32 { return read(1, rest...); };
            pub const main = fn(): i32 {
                let small: i8 = -2;
                let real: f32 = 9.0;
                return pass(small, real);
            };
        )") == 8);
    }
}

TEST_CASE("a C-variadic function value takes extra arguments") {
    const auto with{[&](std::string_view rest) { return fmt::format("{}{}", SUM, rest); }};
    CHECK(helpers::compile_and_run(with(R"(
        const Table = struct { f: extern fn(count: i32, ...): i32 };
        const pass = fn(table: Table, rest: auto...): i32 { return table.f(2, rest...); };
        const through = fn(f: extern fn(count: i32, ...): i32): i32 { return f(0) + f(1, 3i32); };
        pub const main = fn(): i32 {
            let table = Table{ .f = sum };
            return table.f(0) + table.f(2, 4i32, 5i32) + pass(table, 6i32, 7i32) + through(sum);
        };
    )")) == 25);
    CHECK(helpers::raised(
        "pub const f = fn(g: extern fn(count: i32, ...): i32): i32 { return g(); };",
        sema::error::ARITY_MISMATCH));
}

TEST_CASE("a generator or an async function can't be C-variadic") {
    for (const std::string_view keyword : {"gen", "async", "async gen"}) {
        CAPTURE(keyword);
        const auto body{keyword == "async" ? "return n;" : "yield n;"};
        CHECK(helpers::raised(
            fmt::format("pub const f = {} fn(n: i32, ...): i32 {{ {} }};", keyword, body),
            sema::error::MALFORMED_PACK_USE));
    }
    CHECK(helpers::raised(R"(
        const S = struct { b: i32, pub const g = gen fn(self, n: i32, ...): i32 { yield n + self.b; }; };
        pub const k = blk: {
            let mut s: i32 = 0;
            for (S{ .b = 1 }.g(2, 9)) |x| { s += x; }
            break :blk s;
        };
    )",
                          sema::error::MALFORMED_PACK_USE));
}

TEST_CASE("a C-variadic function that infers its result can't give a global its value") {
    for (const std::string_view parameters : {"...", "n: i32, ..."}) {
        CAPTURE(parameters);
        CHECK(helpers::raised(
            fmt::format("const f = fn({}): auto {{ return 1; }};\npub const x = f(0, 1);",
                        parameters),
            sema::error::COMPTIME_EVALUATION_FAILED));
    }
}

} // namespace ghoti::tests
