#include <algorithm>
#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/dumper.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "support/test.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// A Sema run and what its root module's declarations evaluated to
class comptime_run {
  public:
    explicit comptime_run(std::string_view source, const helpers::analysis_settings& settings = {})
        : run_{helpers::analyze_source(source, settings)} {}

    [[nodiscard]] auto out() const -> const sema::outcome& { return *run_->out; }

    [[nodiscard]] auto codes() const -> std::vector<error> {
        std::vector<error> found;
        for (const auto& d : out().diagnostics) { found.emplace_back(d.get_error()); }
        return found;
    }

    [[nodiscard]] auto int_value(std::string_view name) const -> i128 {
        const auto& v{value(name)};
        const auto  exact{
            v.data.visit([](i64 x) -> stdx::option<i128> { return i128{x}; },
                         [](u64 x) -> stdx::option<i128> { return static_cast<i128>(x); },
                         [](i128 x) -> stdx::option<i128> { return x; },
                         [](u128 x) -> stdx::option<i128> { return static_cast<i128>(x); },
                         [](const big_int& x) -> stdx::option<i128> { return x.to_i128(); },
                         [](const auto&) -> stdx::option<i128> { return stdx::none; })};
        return UNWRAP(exact);
    }

    [[nodiscard]] auto bool_value(std::string_view name) const -> bool {
        return UNWRAP(value(name).data.as_opt<bool>());
    }

    [[nodiscard]] auto text_value(std::string_view name) const -> std::string {
        return UNWRAP(value(name).data.as_opt<std::string>());
    }

    [[nodiscard]] auto float_value(std::string_view name) const -> f64 {
        return UNWRAP(value(name).data.as_opt<f128>()).to_f64();
    }

    [[nodiscard]] auto type_name(std::string_view name) const -> std::string {
        const auto index{root_index(name)};
        REQUIRE(pool().is_type(index));
        return run_->ctx->type_display_name(pool().type_at(index));
    }

    // The type of a declaration's comptime value, by name
    [[nodiscard]] auto value_type_name(std::string_view name) const -> std::string {
        return run_->ctx->type_display_name(*value(name).type);
    }

    // The function the program exports as `main`, or `main` itself
    [[nodiscard]] auto main_name() const -> std::string_view { return run_->ctx->user_main_name; }

    [[nodiscard]] auto has_value(std::string_view name) const -> bool {
        return out().root_values.contains(std::string{name});
    }

    [[nodiscard]] auto gir() const -> std::string {
        REQUIRE(out().succeeded());
        std::ostringstream text;
        gir::dumper{text}.dump(*out().gir);
        return text.str();
    }

  private:
    [[nodiscard]] auto pool() const -> ip::pool& { return run_->ctx->pool.intern(); }

    [[nodiscard]] auto root_index(std::string_view name) const -> ip::index {
        const auto found{out().root_values.find(std::string{name})};
        if (found == out().root_values.end()) { FAIL(fmt::format("'{}' has no value", name)); }
        return found->second;
    }

    [[nodiscard]] auto value(std::string_view name) const -> const ip::value& {
        return pool().value_at(root_index(name));
    }

  private:
    stdx::box<helpers::analyzed_program> run_;
};

// Analyzes a program Sema accepts, failing on any diagnostic or stop
[[nodiscard]] auto accepted(std::string_view                  source,
                            const helpers::analysis_settings& settings = {}) -> comptime_run {
    comptime_run run{source, settings};
    if (!run.out().succeeded()) {
        FAIL("Sema reported:\n" << fmt::format("{}", run.out().diagnostics));
    }
    return run;
}

// Analyzes a program Sema reports errors in, failing if it stopped instead
[[nodiscard]] auto rejected(std::string_view                  source,
                            const helpers::analysis_settings& settings = {}) -> comptime_run {
    comptime_run run{source, settings};
    REQUIRE_FALSE(run.out().diagnostics.empty());
    return run;
}

constexpr helpers::analysis_settings UNSAFE{.runtime_safety = false};

} // namespace

TEST_CASE("Primitive literal constant eval") {
    const auto run{accepted("const a: i32 = 42; const b: bool = true; const c: f64 = 3.14;")};
    CHECK(run.int_value("a") == 42);
    CHECK(run.bool_value("b"));
    CHECK(run.float_value("c") == 3.14);
}

TEST_CASE("Integer arithmetic and bitwise folding constant eval") {
    const auto run{accepted(R"(
        const add = 2 + 3;
        const sub = 10 - 4;
        const mul = 10 * 3;
        const div = 10 / 2;
        const mod = 10 % 3;
        const neg = -(-3);
        const shl = 1 << 4;
        const shr = 16 >> 2;
        const band = 10 & 12;
        const bor = 10 | 5;
        const bxor = 10 ^ 12;
        const bnot = ~0;
    )")};
    for (const auto& [name, expected] : std::initializer_list<std::pair<std::string_view, i128>>{
             {"add", 5},
             {"sub", 6},
             {"mul", 30},
             {"div", 5},
             {"mod", 1},
             {"neg", 3},
             {"shl", 16},
             {"shr", 4},
             {"band", 8},
             {"bor", 15},
             {"bxor", 6},
             {"bnot", -1},
         }) {
        CHECK(run.int_value(name) == expected);
    }
}

TEST_CASE("Boolean logic and comparisons constant eval") {
    const auto run{accepted(R"(
        const t_and = true and false;
        const t_or = true or false;
        const t_not = !true;
        const t_gt = 5 > 3;
        const t_lt = 5 < 3;
        const t_eq = 5 == 5;
        const t_neq = 5 != 4;
    )")};
    for (const auto& [name, expected] : std::initializer_list<std::pair<std::string_view, bool>>{
             {"t_and", false},
             {"t_or", true},
             {"t_not", false},
             {"t_gt", true},
             {"t_lt", false},
             {"t_eq", true},
             {"t_neq", true},
         }) {
        CHECK(run.bool_value(name) == expected);
    }
}

TEST_CASE("Compile-time builtins constant eval") {
    SECTION("Sizes and alignments of scalars") {
        const auto run{accepted(R"(
            const sz_u8 = @sizeOf(u8);
            const sz_u32 = @sizeOf(u32);
            const sz_u64 = @sizeOf(u64);
            const al_u32 = @alignOf(u32);
            const al_u64 = @alignOf(u64);
        )")};
        CHECK(run.int_value("sz_u8") == 1);
        CHECK(run.int_value("sz_u32") == 4);
        CHECK(run.int_value("sz_u64") == 8);
        CHECK(run.int_value("al_u32") == 4);
        CHECK(run.int_value("al_u64") == 8);
    }

    SECTION("Arrays") { CHECK(accepted("const sz = @sizeOf([4]u8);").int_value("sz") == 4); }
    SECTION("Math builtins") {
        CHECK(accepted("const v_abs = @abs(-42);").int_value("v_abs") == 42);
        CHECK(accepted("const x: u8 = 1; const v_clz = @clz(x);").int_value("v_clz") == 7);
        CHECK(accepted("const x: u32 = 7; const v_pop = @popCount(x);").int_value("v_pop") == 3);
        CHECK(accepted("const v_max = @max(3, 9);").int_value("v_max") == 9);
    }
}

TEST_CASE("sizeOf/alignOf of pointer-width types follow the target's pointer width") {
    constexpr std::string_view SOURCE{"const sz_usize = @sizeOf(usize); const al_usize = "
                                      "@alignOf(usize);"};
    const auto                 host{accepted(SOURCE)};
    CHECK(host.int_value("sz_usize") == sizeof(void*));
    CHECK(host.int_value("al_usize") == sizeof(void*));

    helpers::analysis_settings i686{};
    i686.target_opts.triple_str = "i686-unknown-linux-gnu";
    const auto narrow{accepted(SOURCE, i686)};
    CHECK(narrow.int_value("sz_usize") == 4);
    CHECK(narrow.int_value("al_usize") == 4);

    const auto pointer{accepted("const sz_ptr = @sizeOf(^i32);")};
    CHECK(pointer.int_value("sz_ptr") == sizeof(void*));
}

TEST_CASE("Target builtins constant eval") {
    CHECK(accepted("const os_name = @targetOs();").has_value("os_name"));
    CHECK(accepted("const ptr_bits = @targetPtrBits();").int_value("ptr_bits") == 64);
}

TEST_CASE("Target enum comparison folds against a bare member") {
    const auto run{accepted("const here = @targetOs(); const eq = @targetOs() == here;")};
    CHECK(run.bool_value("eq"));
}

TEST_CASE("MulAdd and TagName constant eval") {
    CHECK(accepted("const v_mul_add = @mulAdd(i32, 2, 3, 4);").int_value("v_mul_add") == 10);
    const auto run{accepted("const Color = enum { RED, GREEN, BLUE };\n"
                            "const tag = @tagName(Color.GREEN);\nconst len = tag.len;")};
    CHECK(run.int_value("len") == 5);
}

TEST_CASE("Const symbol reference propagation constant eval") {
    const auto run{accepted("const N = 4;\nconst M = N * 2;\nconst K = M + N;")};
    CHECK(run.int_value("M") == 8);
    CHECK(run.int_value("K") == 12);
}

TEST_CASE("Array dimension resolution constant eval") {
    const auto run{accepted("const N = 4; const a: [N * 2]u8 = [8]u8{1, 2, 3, 4, 5, 6, 7, 8};")};
    CHECK(run.value_type_name("a") == "[8]u8");
}

TEST_CASE("Const eval function evaluation") {
    const auto run{accepted(R"(
        const add = fn(a: i32, b: i32): i32 {
            let sum = a + b;
            return sum;
        };
        const max_val = fn(a: i32, b: i32): i32 {
            if (a > b) {
                return a;
            } else {
                return b;
            }
        };
        const res_add = add(40, 2);
        const res_max = max_val(100, 42);
    )")};
    CHECK(run.int_value("res_add") == 42);
    CHECK(run.int_value("res_max") == 100);
}

TEST_CASE("Const eval variable mutation and loops") {
    const auto run{accepted(R"(
        const loop_sum = fn(n: i32): i32 {
            let mut i = 1;
            let mut sum = 0;
            while (i <= n) {
                sum += i;
                i += 1;
            }
            return sum;
        };
        const collatz = fn(start: i32): i32 {
            let mut n = start;
            let mut steps = 0;
            while (n > 1) {
                if (n % 2 == 0) {
                    n /= 2;
                } else {
                    n = 3 * n + 1;
                }
                steps += 1;
            }
            return steps;
        };
        const sum_10 = loop_sum(10);
        const collatz_6 = collatz(6);
    )")};
    CHECK(run.int_value("sum_10") == 55);
    CHECK(run.int_value("collatz_6") == 8);
}

TEST_CASE("Const eval for loops over ranges and arrays") {
    const auto run{accepted(R"(
        const range_sum = fn(n: i32): i32 {
            let mut sum = 0;
            for (1..(n + 1)) |i| {
                sum += i;
            }
            return sum;
        };
        const arr_sum = fn(): i32 {
            let mut sum = 0;
            for (0..3, [_]i32{10, 20, 30}) |i, val| {
                sum += val;
            }
            return sum;
        };
        const r_sum_10 = range_sum(10);
        const a_sum = arr_sum();
    )")};
    CHECK(run.int_value("r_sum_10") == 55);
    CHECK(run.int_value("a_sum") == 60);
}

TEST_CASE("Array constant eval indexing") {
    const auto run{accepted(R"(
        const arr = [_]i32{10, 20, 30, 40};
        const elem0 = arr[0];
        const elem2 = arr[2];
    )")};
    CHECK(run.int_value("elem0") == 10);
    CHECK(run.int_value("elem2") == 30);
}

TEST_CASE("Struct member constant eval access") {
    const auto run{accepted(R"(
        const Point = struct { x: i32, y: i32 };
        const pt = Point{ .x = 15, .y = 25 };
        const px = pt.x;
        const py = pt.y;
    )")};
    CHECK(run.int_value("px") == 15);
    CHECK(run.int_value("py") == 25);
}

TEST_CASE("Union constant eval active and inactive member access") {
    const auto run{rejected(R"(
        const Payload = union(enum) { int_val: i32, float_val: f64 };
        const u = Payload{ .int_val = 42 };
        const active_val = u.int_val;
        const inactive_val = u.float_val;
    )")};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK(run.int_value("active_val") == 42);
    CHECK_FALSE(run.has_value("inactive_val"));
}

TEST_CASE("Match constant eval expression evaluation") {
    const auto run{accepted(R"(
        const classify = fn(x: i32): i32 {
            return match (x) {
                0 => 100,
                1 => 200,
                _ => 300,
            };
        };
        const Color = enum { RED, GREEN, BLUE };
        const color_code = fn(c: Color): i32 {
            return match (c) {
                .RED => 10,
                .GREEN => 20,
                .BLUE => 30,
            };
        };
        const c0 = classify(0);
        const c1 = classify(1);
        const c99 = classify(99);
        const code_red = color_code(Color.RED);
        const code_blue = color_code(.BLUE);
    )")};
    CHECK(run.int_value("c0") == 100);
    CHECK(run.int_value("c1") == 200);
    CHECK(run.int_value("c99") == 300);
    CHECK(run.int_value("code_red") == 10);
    CHECK(run.int_value("code_blue") == 30);
}

TEST_CASE("Resolve deferred call returning type") {
    const auto run{accepted(R"(
        const choose_type = fn(is_64: bool): type {
            if (is_64) {
                return i64;
            } else {
                return i32;
            }
        };
        const TypeA = choose_type(true);
        const TypeB = choose_type(false);
    )")};
    CHECK(run.type_name("TypeA") == "i64");
    CHECK(run.type_name("TypeB") == "i32");
    // A function returning `type` only runs at compile time, so it has no GIR function
    CHECK_FALSE(run.gir().contains("fn choose_type"));
}

TEST_CASE("Division by zero failure handling in constant eval") {
    const auto run{rejected("const bad = 10 / 0;")};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK_FALSE(run.has_value("bad"));
}

TEST_CASE("Builtin const eval @This") {
    const auto run{accepted(R"(
        const Node = struct {
            val: i32,

            const Self = @This();
            pub const bar = fn(s: &Self): i32 { return 0; };
        };
        const sz = @sizeOf(Node);
        const al = @alignOf(Node);
    )")};
    CHECK(run.int_value("sz") == 4);
    CHECK(run.int_value("al") == 4);
}

TEST_CASE("Volatile variables refuse constant folding in const eval") {
    const auto run{rejected("const v: volatile i32 = 42; const read_v = v;")};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
}

TEST_CASE("Const eval string concatenation and comparison folding") {
    const auto run{accepted(R"(
        const greeting = "Hello, " + "world!";
        const is_same = "ghoti" == "ghoti";
        const is_diff = "ghoti" != "c";
        const is_less = "apple" < "banana";
        const is_greater = "b" >= "ab";
    )")};
    CHECK(run.text_value("greeting") == "Hello, world!");
    CHECK(run.value_type_name("greeting") == "[13:0]u8");
    for (const auto name : {"is_same", "is_diff", "is_less", "is_greater"}) {
        CHECK(run.bool_value(name));
    }
}

TEST_CASE("Const eval @setEvalRecursionLimit in function scope") {
    const auto run{accepted(R"(
        const count_loop = fn(n: i32): i32 {
            @setEvalRecursionLimit(10);
            let mut i = 0;
            while (i < n) { i += 1; }
            return i;
        };
        const res = count_loop(5);
    )")};
    CHECK(run.int_value("res") == 5);
}

TEST_CASE("Const eval folds @export to void and the resolver names the entry point") {
    const auto run{accepted(
        R"(const custom_entry = fn(): void {}; const setup = @export(custom_entry, .{ .name = "main" });)")};
    CHECK(run.main_name() == "custom_entry");
    CHECK(run.value_type_name("setup") == "void");
}

TEST_CASE("Const eval folds method call on struct instance") {
    const auto run{accepted(R"(
        const Point = struct { x: i32, pub const sum = fn(self): i32 { return self.x; }; };
        const p = Point{ .x = 4 };
        const s = p.sum();
    )")};
    CHECK(run.int_value("s") == 4);
}

TEST_CASE("Const eval folds impl method call") {
    const auto run{accepted(R"(
        const Rect = struct { w: i32, h: i32 };
        impl Rect { pub const area = fn(self): i32 { return self.w * self.h; }; }
        const r = Rect{ .w = 6, .h = 7 };
        const a = r.area();
    )")};
    CHECK(run.int_value("a") == 42);
}

TEST_CASE("unlabeled comptime block in statement position executes at compile time") {
    const auto run{accepted(R"(
        pub const main = fn(): i32 {
            comptime {
                let a = 40;
                let b = 2;
                @assert(a + b == 42);
            }
            return 0;
        };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("ret i32 0"));
    CHECK_FALSE(gir.contains("add i32"));
}

TEST_CASE("Const eval rejects reached unreachable code") {
    const auto run{
        rejected("const bad = fn(): i32 { unreachable; };\nconst call_bad = bad();", UNSAFE)};
    CHECK(run.codes() == std::vector{error::UNREACHABLE_CODE_REACHED});
}

TEST_CASE("Const eval unreachable in conditional branches") {
    constexpr std::string_view PICK{R"(
        const pick = fn(x: i32): i32 {
            if (x == 0) {
                return 42;
            } else {
                unreachable;
            }
        };
    )"};

    SECTION("Dead branch with unreachable does not error") {
        const auto run{accepted(fmt::format("{}const a = pick(0);", PICK), UNSAFE)};
        CHECK(run.int_value("a") == 42);
    }

    SECTION("Taken branch with unreachable errors") {
        const auto run{rejected(fmt::format("{}const b = pick(1);", PICK), UNSAFE)};
        CHECK(run.codes() == std::vector{error::UNREACHABLE_CODE_REACHED});
    }
}

TEST_CASE("Const eval unreachable in match expression") {
    SECTION("Unreached catch-all arm does not error") {
        const auto run{accepted(R"(
            const dispatch = fn(tag: i32): i32 {
                return match (tag) {
                    0 => 10,
                    1 => 20,
                    _ => unreachable,
                };
            };
            const res = dispatch(0);
        )",
                                UNSAFE)};
        CHECK(run.int_value("res") == 10);
    }

    SECTION("Reached unreachable arm errors") {
        const auto run{rejected(R"(
            const dispatch = fn(tag: i32): i32 {
                return match (tag) {
                    0 => 10,
                    _ => unreachable,
                };
            };
            const res = dispatch(99);
        )",
                                UNSAFE)};
        CHECK(run.codes() == std::vector{error::UNREACHABLE_CODE_REACHED});
    }
}

TEST_CASE("`unroll for` iterating over `[]u8` parameter") {
    const auto run{accepted(R"(
        const parse_usize = fn(comptime digits: []u8): usize {
            comptime let mut n: usize = 0;
            unroll for (digits) |c| { n = n * 10 + @intCast(usize, c - '0'); }
            return n;
        };
        const parsed = parse_usize("42");
    )")};
    CHECK(run.int_value("parsed") == 42);
}

TEST_CASE("`loop` infinite loop expression in `const_eval`") {
    const auto run{rejected(R"(
        const find_val = fn(): i32 {
            comptime let mut i = 0;
            loop {
                i = i + 1;
                if (i < 5) { continue; }
                if (i == 5) { break; }
            }
            return i;
        };
        const res = find_val();
    )")};
    CHECK(run.int_value("res") == 5);
    CHECK(run.codes() == std::vector{error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE});
}

TEST_CASE("`defer` in `const_eval`") {
    const auto run{accepted(R"(
        const test_defer = fn(): i32 {
            comptime let mut x = 1;
            {
                defer x = x + 10;
                x = x + 1;
            }
            return x;
        };
        const res = test_defer();
    )")};
    CHECK(run.int_value("res") == 12);
    CHECK(run.gir().contains("ret i32 12"));
}

TEST_CASE("multiple `defer` statements in `const_eval` execute in LIFO order") {
    const auto run{accepted(R"(
        const test_order = fn(): i32 {
            comptime let mut x = 0;
            {
                defer x = x * 10 + 1;
                defer x = x * 10 + 2;
                defer x = x * 10 + 3;
                x = 4;
            }
            return x;
        };
        const res = test_order();
    )")};
    CHECK(run.int_value("res") == 4'321);
}

constexpr std::string_view RESULT_WITH_IMPLS{R"(
    const Result = fn(comptime T: type, comptime E: type): type { return union(enum) { ok: T, err: E }; };
    impl(T: type, E: type) builtin.Unwrappable for Result(T, E) {
        const Output = T;
        const Residual = E;
        pub const branch = fn(&mut? self): builtin.Flow(&mut? T, E) {
            return match (self) {
                .ok(|&mut? v|) => .{ .@"continue" = v },
                .err(|e|) => .{ .@"break" = e },
            };
        };
    }
    impl(T: type, E: type) builtin.Rewrappable for Result(T, E) {
        const Residual = E;
        pub const from_residual = fn(r: E): @This() { return .{ .err = r }; };
    }
    const R = Result(i32, i32);
)"};

TEST_CASE("`errdefer` in `const_eval`") {
    const auto run{accepted(fmt::format("{}{}", RESULT_WITH_IMPLS, R"(
        const fail = fn(): R { return R{ .err = 42 }; };
        const test_err = fn(log: &mut i32): R {
            errdefer |e| log = e;
            let v = fail()?;
            return R{ .ok = v };
        };
        const run_err = fn(): i32 {
            let mut log: i32 = 0;
            _ = test_err(&mut log);
            return log;
        };
        const final_log = run_err();
    )"))};
    CHECK(run.int_value("final_log") == 42);
}

TEST_CASE("`errdefer` capture by const ref and const ptr in `const_eval`") {
    const auto run{accepted(fmt::format("{}{}", RESULT_WITH_IMPLS, R"(
        const fail = fn(): R { return R{ .err = 77 }; };
        const test_ref = fn(log: &mut i32): R {
            errdefer |&e| log = e;
            let v = fail()?;
            return R{ .ok = v };
        };
        const test_ptr = fn(log: &mut i32): R {
            errdefer |^p| log = *p;
            let v = fail()?;
            return R{ .ok = v };
        };
        const run_ref = fn(): i32 {
            let mut log: i32 = 0;
            _ = test_ref(&mut log);
            return log;
        };
        const run_ptr = fn(): i32 {
            let mut log: i32 = 0;
            _ = test_ptr(&mut log);
            return log;
        };
        const final_ref = run_ref();
        const final_ptr = run_ptr();
    )"))};
    CHECK(run.int_value("final_ref") == 77);
    CHECK(run.int_value("final_ptr") == 77);
}

TEST_CASE("A comptime store under a runtime condition is rejected") {
    const auto run{rejected(R"(
        const f = fn(flag: bool): usize {
            comptime let mut n: usize = 0;
            if (flag) { n += 1; }
            return n;
        };
    )")};
    CHECK(run.codes() == std::vector{error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE});
    CHECK(run.out().diagnostics[0].get_error() == sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE);
}

TEST_CASE("A comptime store outside runtime control flow folds into the runtime body") {
    const auto run{accepted("const f = fn(): i32 { comptime let mut n = 1; n += 2; n *= 3; return "
                            "n; };")};
    CHECK(run.gir().contains("ret i32 9"));
}

TEST_CASE("A comptime store of a runtime value is rejected") {
    const auto run{
        rejected("const f = fn(x: i32): i32 { comptime let mut n: i32 = 0; n = x; return n; };")};
    CHECK(run.codes() == std::vector{error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE});
}

TEST_CASE("A pure comptime call is memoized") {
    const auto run{accepted(R"(
        const fib = fn(n: u64): u64 {
            if (n < 2) { return n; }
            return fib(n - 1) + fib(n - 2);
        };
        const f = fib(40);
    )")};
    CHECK(run.int_value("f") == 102'334'155);
}

TEST_CASE("Comptime recursion is bounded by the recursion limit") {
    SECTION("The default limit") {
        const auto run{
            rejected("const r = fn(n: i32): i32 { return r(n + 1); };\nconst x = r(0);")};
        CHECK(run.codes() == std::vector{error::COMPTIME_RECURSION_LIMIT_EXCEEDED});
    }

    SECTION("`@setEvalRecursionLimit` scopes over the rest of its body and the calls it makes") {
        const auto run{rejected(R"(
            const r = fn(n: i32): i32 {
                @setEvalRecursionLimit(10);
                if (n == 0) { return 0; }
                return 1 + r(n - 1);
            };
            const deep = r(20);
            const shallow = r(5);
        )")};
        CHECK(run.codes() == std::vector{error::COMPTIME_RECURSION_LIMIT_EXCEEDED});
        CHECK(run.int_value("shallow") == 5);
        CHECK_FALSE(run.has_value("deep"));
    }
}

TEST_CASE("Comptime loops are bounded by the unroll limit") {
    constexpr std::string_view LOOP{
        "let mut i = 0; while (i < 300) { i += 1; } return i; };\nconst x = s();"};

    SECTION("The default limit") {
        const auto run{rejected(fmt::format("const s = fn(): i32 {{ {}", LOOP))};
        CHECK(run.codes() == std::vector{error::UNROLLED_LOOP_LIMIT});
    }

    SECTION("`@setEvalUnrollLimit` raises it") {
        const auto run{
            accepted(fmt::format("const s = fn(): i32 {{ @setEvalUnrollLimit(1000); {}", LOOP))};
        CHECK(run.int_value("x") == 300);
    }

    SECTION("`@setEvalUnrollLimit` raises it in a top-level comptime block") {
        const auto run{accepted(R"(
            comptime {
                @setEvalUnrollLimit(1000);
                let mut i = 0;
                while (i < 300) { i += 1; }
            }
        )")};
        CHECK(run.codes().empty());
    }

    SECTION("`@setEvalUnrollLimit` scopes over the block it is written in") {
        const auto run{rejected(R"(
            comptime {
                { @setEvalUnrollLimit(1000); }
                let mut i = 0;
                while (i < 300) { i += 1; }
            }
        )")};
        CHECK(run.codes() == std::vector{error::UNROLLED_LOOP_LIMIT});
    }

    SECTION("A limit set in a function doesn't outlive its call") {
        const auto run{
            rejected(fmt::format("const raise = fn(): void {{ @setEvalUnrollLimit(1000); }};\n"
                                 "const s = fn(): i32 {{ raise(); {}",
                                 LOOP))};
        CHECK(run.codes() == std::vector{error::UNROLLED_LOOP_LIMIT});
    }
}

TEST_CASE("An error inside a comptime call names the call stack in notes") {
    const auto run{rejected(R"(
        const inner = fn(x: i32): i32 { return x / 0; };
        const outer = fn(x: i32): i32 { return inner(x); };
        const v = outer(1);
    )")};
    REQUIRE(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    const auto& notes{run.out().diagnostics[0].get_notes()};
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].text == "in the compile-time call to 'test.inner'");
    CHECK(notes[1].text == "in the compile-time call to 'test.outer'");
}

TEST_CASE("A declaration that is only `@compileError` fires where it is used") {
    SECTION("Unused, it reports nothing") {
        const auto run{
            accepted(R"(const X = @compileError("nope"); const f = fn(): i32 { return 1; };)")};
        CHECK_FALSE(run.has_value("X"));
    }

    SECTION("Used, it reports its message at the use") {
        const auto run{rejected(R"(const X = @compileError("nope"); const y = X;)")};
        CHECK(run.codes() == std::vector{error::COMPILE_ERROR_REACHED});
        CHECK(run.out().diagnostics[0].get_message() == "nope");
    }
}

TEST_CASE("Reaching `@compileError` in an analyzed body reports it") {
    const auto run{rejected(R"(const f = fn(): i32 { @compileError("in body"); return 1; };)")};
    CHECK(run.codes() == std::vector{error::COMPILE_ERROR_REACHED});
}

TEST_CASE("A comptime block can't read a runtime value") {
    const auto run{rejected(
        "const f = fn(x: i32): i32 { let mut y = x; comptime { let a = y; _ = a; } return y; };")};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK(run.out().diagnostics[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
}

TEST_CASE("A runtime argument to a comptime parameter is reported at the argument, once (#1045)") {
    const auto run{rejected(R"(
const Layout = struct { size: usize };
const buckets_for = fn(n: usize, comptime layout: Layout): usize { return n * layout.size; };
const Table = struct {
    len: usize,
    const double = fn(&mut self): usize { return self.len * 2; };
    pub const with_capacity = fn(n: usize, layout: Layout): usize {
        let mut result = Table{ .len = buckets_for(n, layout) };
        _ = result.double();
        return result.len;
    };
};
)")};
    // A `let mut` its failed first store never typed reads as nothing, with no error of its own
    REQUIRE(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    const auto& d{run.out().diagnostics[0]};
    CHECK(d.get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
    REQUIRE(d.get_span());
    CHECK(d.get_span()->start.line + 1 == 8);
    CHECK(d.get_span()->start.column + 1 == 55);
}

TEST_CASE("A labeled comptime block yields its break value") {
    const auto run{accepted(
        "const f = fn(): i32 { const v = comptime blk: { let a = 40; break :blk a + 2; }; return "
        "v; };")};
    CHECK(run.gir().contains("ret i32 42"));
}

TEST_CASE("An immutable `let` is comptime-known on demand") {
    SECTION("A comptime read runs its initializer at compile time") {
        const auto run{accepted(R"(
            const sq = fn(x: i32): i32 { return x * x; };
            const g = fn(): i32 {
                let n = sq(3);
                if comptime (n == 9) { return 1; } else { return true; }
            };
        )")};
        CHECK(run.gir().contains("ret i32 1"));
    }

    SECTION("An initializer that reads a `let mut` can't be") {
        const auto run{rejected(R"(
            const g = fn(): i32 {
                let mut q = 3;
                let n = q;
                if comptime (n == 3) { return 1; }
                return 0;
            };
        )")};
        CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
        const auto& d{run.out().diagnostics[0]};
        CHECK(d.get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
        REQUIRE(d.get_notes().size() == 1);
        CHECK(d.get_notes()[0].text == "'n' could not be evaluated at compile time");
    }
}

TEST_CASE("A call returning `type` runs at compile time from runtime code") {
    const auto run{accepted(R"(
        const pick = fn(wide: bool): type { if (wide) { return i64; } return i32; };
        const f = fn(): i64 { let x: pick(true) = 5; return x; };
    )")};
    CHECK(run.gir().contains("alloca") == false);
    CHECK(run.gir().contains("ret i64 5"));
}

TEST_CASE("`unroll for` unrolls a range/array/pack driver without error") {
    helpers::expect_accepted(R"(
        const use = fn(): void {
            let mut sum = 0;
            unroll for (0..3) |v| { sum = sum + v; }
        };
    )");
    helpers::expect_accepted(R"(
        const arr: [3]i32 = .{1, 2, 3};
        const use = fn(): void {
            let mut sum = 0;
            unroll for (arr) |v| { sum = sum + v; }
        };
    )");
    helpers::expect_accepted(R"(
        const f = fn(rest...): void {
            let mut sum = 0;
            unroll for (rest) |e| { sum = sum + e; }
        };
        const use = fn(): void { f(1, 2, 3); };
    )");
}

TEST_CASE("`unroll for`'s trip count must be known at compile time") {
    CHECK(helpers::raised(R"(
        let use = fn(a: usize): void {
            unroll for (0..a) |v| { _ = v; }
        };
    )",
                          sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));
    CHECK(helpers::raised(R"(
        let use = fn(a: [3]i32): void {
            unroll for (a) |v| { _ = v; }
        };
    )",
                          sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            unroll for (0..) |v| { _ = v; }
        };
    )",
                          sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));
}

TEST_CASE("`unroll for` rejects mismatched-length drivers and a non-trailing open range") {
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            const a: [2]i32 = .{1, 2};
            const b: [3]i32 = .{3, 4, 5};
            unroll for (a, b) |x, y| { _ = x; _ = y; }
        };
    )",
                          sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));

    CHECK(helpers::raised(R"(
        const use = fn(): void {
            const a: [2]i32 = .{1, 2};
            unroll for (0.., a) |i, x| { _ = i; _ = x; }
        };
    )",
                          sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC));
}

TEST_CASE("`unroll for` rejects a `break`/`continue` at its own iteration boundary") {
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            unroll for (0..3) |v| { if (v == 1) { break; } }
        };
    )",
                          sema::error::UNROLLED_LOOP_BREAK));
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            unroll for (0..3) |v| { if (v == 1) { continue; } }
        };
    )",
                          sema::error::UNROLLED_LOOP_CONTINUE));
}

TEST_CASE("`unroll for`'s break/continue restriction does not reach a nested ordinary loop") {
    helpers::expect_accepted(R"(
        const use = fn(): void {
            unroll for (0..3) |v| {
                for (0..v) |j| { if (j == 0) { break; } }
            }
        };
    )");
}

TEST_CASE("`unroll while` rejects runtime `break`/`continue`") {
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll while (true) { if (n == 1) { break; } n = n + 1; }
        };
    )",
                          sema::error::UNROLLED_LOOP_BREAK));
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll while (true) { if (n == 1) { continue; } n = n + 1; }
        };
    )",
                          sema::error::UNROLLED_LOOP_CONTINUE));
}

TEST_CASE("`unroll while` allows compile-time `break` and `continue`") {
    helpers::expect_accepted(R"(
        const use = fn(): void {
            comptime let mut n = 0;
            unroll while (n < 5) {
                if comptime (n == 2) {
                    n = n + 2;
                    continue;
                }
                if comptime (n >= 4) {
                    break;
                }
                n = n + 1;
            }
        };
    )");
}

TEST_CASE("`unroll do ... while` rejects runtime jumps and allows compile-time jumps") {
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll do { if (n == 1) { break; } } while (true);
        };
    )",
                          sema::error::UNROLLED_LOOP_BREAK));
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll do { if (n == 1) { continue; } } while (true);
        };
    )",
                          sema::error::UNROLLED_LOOP_CONTINUE));

    helpers::expect_accepted(R"(
        const use = fn(): void {
            comptime let mut n = 0;
            unroll do {
                if comptime (n == 1) { break; }
                n = n + 1;
            } while (n < 5);
        };
    )");
}

TEST_CASE("`unroll loop` rejects runtime jumps and allows compile-time jumps") {
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll loop { if (n == 1) { break; } }
        };
    )",
                          sema::error::UNROLLED_LOOP_BREAK));
    CHECK(helpers::raised(R"(
        const use = fn(): void {
            let mut n = 0;
            unroll loop { if (n == 1) { continue; } }
        };
    )",
                          sema::error::UNROLLED_LOOP_CONTINUE));

    helpers::expect_accepted(R"(
        const use = fn(): void {
            comptime let mut n = 0;
            unroll loop {
                if comptime (n == 3) { break; }
                n = n + 1;
            }
        };
    )");
}

TEST_CASE("`comptime let mut` is a legal mutable comptime local") {
    helpers::expect_accepted("comptime let mut n = 0;");
    helpers::expect_accepted("comptime let mut n: i32 = 0;");
}

TEST_CASE("`&`/`^` on a `comptime let mut` is a compile error") {
    CHECK(helpers::raised("const use = fn(): void { comptime let mut n = 0; let p = &n; };",
                          sema::error::COMPTIME_MUT_ADDRESS_OF));
    CHECK(helpers::raised("const use = fn(): void { comptime let mut n = 0; let p = ^n; };",
                          sema::error::COMPTIME_MUT_ADDRESS_OF));
}

TEST_CASE("a `type` parameter without `comptime` is an error") {
    helpers::expect_diagnostics(
        "const f = fn(t: type): i32 { _ = t; return 0; };",
        sema::diagnostic{sema::error::TYPE_PARAM_NOT_COMPTIME, std::pair{0UZ, 13UZ}});
    helpers::expect_diagnostics(
        "const f = fn(comptime a: type, b: type): i32 { return 0; };",
        sema::diagnostic{sema::error::TYPE_PARAM_NOT_COMPTIME, std::pair{0UZ, 31UZ}});
}

TEST_CASE("`comptime` on a parameter typed by an earlier generic type param isn't redundant") {
    helpers::expect_accepted(
        "const Point = fn(comptime T: type, comptime default_z: T): type { return T; };");
}

TEST_CASE("a `var` binding cannot hold a `type` value") {
    const auto mutable_type_diag = [](usize col) {
        return sema::diagnostic{sema::error::MUTABLE_TYPE_BINDING, std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("let mut a: type = i32;", mutable_type_diag(0UZ));
    helpers::expect_diagnostics("let mut a = i32;", mutable_type_diag(0UZ));
    helpers::expect_diagnostics("let mut a = ^mut i32;", mutable_type_diag(0UZ));
    helpers::expect_diagnostics("let mut a = []u8;", mutable_type_diag(0UZ));
    helpers::expect_diagnostics("const S = struct { x: i32 }; let mut a = S;",
                                mutable_type_diag(29UZ));
    helpers::expect_diagnostics(
        "const Box = fn(comptime T: type): type { return struct { v: T }; }; let mut a = Box(i32);",
        mutable_type_diag(68UZ));

    helpers::expect_accepted("const a: type = i32;");
    helpers::expect_accepted("const a = i32;");
    helpers::expect_accepted("const a: type = i32;");
    helpers::expect_accepted("const a = i32;");
    helpers::expect_accepted("const S = struct { x: i32 };");
    helpers::expect_accepted("const f = fn(comptime t: type): i32 { _ = t; return 0; };");

    helpers::expect_accepted("const P = struct { x: i32 }; let mut p: P = undefined;");
    helpers::expect_accepted("let mut arr: [2uz]i32 = [_]i32{1, 2};");
}

TEST_CASE("a `let` binding cannot hold an aggregate of `type`s") {
    const auto mutable_holder_diag = [](usize col) {
        return sema::diagnostic{sema::error::MUTABLE_TYPE_BINDING, std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("let mut ts = [_]type{ i32, u8 };", mutable_holder_diag(0));
    helpers::expect_diagnostics("let ts = [_]type{ i32, u8 };", mutable_holder_diag(0));
    helpers::expect_diagnostics("let mut ts: [2]type = undefined;", mutable_holder_diag(0));
    helpers::expect_diagnostics("const S = struct { t: type }; let mut s = S{ .t = i32 };",
                                mutable_holder_diag(30));

    helpers::expect_accepted("const ts = [_]type{ i32, u8 };");
    helpers::expect_accepted("const ts = [_]type{ i32, u8 };");
    helpers::expect_accepted("const ts: [2]type = .{ i32, u8 };");
    helpers::expect_accepted("const ts: []type = &.{ i32, u8 };");
    helpers::expect_accepted("const S = struct { t: type }; const s = S{ .t = i32 };");
}

TEST_CASE("if comptime: a non-foldable condition still resolves both arms") {
    const auto [codes, _]{
        helpers::resolve_diags("let f = fn(param: bool): i32 { if comptime (param) { return 1; } "
                               "else { return still_undeclared; } };")};
    REQUIRE_FALSE(codes.empty());
    CHECK(codes[0] == sema::error::UNDECLARED_IDENTIFIER);
}

TEST_CASE("if comptime: a generic body prunes per instantiation") {
    CHECK(helpers::resolve_diags(R"(
        const pick = fn(x: auto): i32 {
            if comptime (@TypeOf(x) == u8) {
                return undeclared_only_in_dead_generic_arm(x);
            } else {
                return 32;
            }
        };
        const r = pick(0i64);
    )")
              .codes.empty());
}

TEST_CASE("if comptime: a folded non-generic condition resolves only the live arm") {

    SECTION("@compileError in the pruned arm stays silent") {
        CHECK(helpers::resolve_diags(
                  "const f = fn(): i32 { if comptime (false) { @compileError(\"dead\"); } "
                  "else { return 0; } };")
                  .codes.empty());
    }

    SECTION("@compileError in the live arm still fires") {
        const auto [codes, _]{helpers::resolve_diags(
            "const f = fn(): i32 { if comptime (true) { @compileError(\"live\"); } "
            "else { return 0; } };")};
        REQUIRE_FALSE(codes.empty());
        CHECK(codes[0] == sema::error::COMPILE_ERROR_REACHED);
    }
}

TEST_CASE("deferred @compileError: an unreferenced declaration is inert") {
    CHECK(helpers::resolve_diags(R"(
        pub const BROKEN = @compileError("port this C macro by hand");

        pub const main = fn(): i32 { return 0; };
    )")
              .codes.empty());
}

TEST_CASE("deferred @compileError: referencing the declaration reports its message") {
    const auto res{helpers::resolve_diags(R"(
        const BROKEN = @compileError("port this C macro by hand");

        pub const main = fn(): i32 { return BROKEN; };
    )")};
    REQUIRE_FALSE(res.codes.empty());
    CHECK(res.codes.front() == sema::error::COMPILE_ERROR_REACHED);
    CHECK(res.message_contains("port this C macro by hand"));
}

TEST_CASE("deferred @compileError: the message surfaces at the use site, not the declaration") {
    const auto res{helpers::resolve_diags(R"(
        const A = @compileError("first");
        const B = @compileError("second");

        pub const main = fn(): i32 { return B; };
    )")};
    REQUIRE_FALSE(res.codes.empty());
    CHECK(res.message_contains("second"));
    CHECK_FALSE(res.message_contains("first"));
}

TEST_CASE("deferred @compileError: only fires for the whole-initializer form") {
    const auto res{helpers::resolve_diags(R"(
        const X = 1 + @compileError("still eager");

        pub const main = fn(): i32 { return 0; };
    )")};
    REQUIRE_FALSE(res.codes.empty());
    CHECK(res.message_contains("still eager"));
}

TEST_CASE("@compileError: a message built with `++` is reported in full") {
    const auto res{helpers::resolve_diags(R"(
        pub const main = fn(): i32 {
            comptime { @compileError("expected an int, found " ++ @typeName(bool)); }
            return 0;
        };
    )")};
    REQUIRE_FALSE(res.codes.empty());
    CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("@compileError: a generic's error is reported from its instantiation") {
    const auto res{helpers::resolve_diags(R"(
        const only_bool = fn(val: auto): bool {
            const V = @TypeOf(val);
            if comptime (V == bool) { return val; } else @compileError("not a bool: " ++ @typeName(V));
        };
        pub const main = fn(): i32 {
            _ = only_bool(1.5);
            return 0;
        };
    )")};
    CHECK(std::ranges::contains(res.codes, sema::error::COMPILE_ERROR_REACHED));
    CHECK(res.has_code(sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("The `*WithOverflow` builtins fold at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const flag = fn(b: bool): i32 { return if (b) 1 else 0; };
        const add = fn(a: u8, b: u8): i32 {
            let r = @addWithOverflow(a, b);
            return @as(i32, r[0]) * 10 + flag(r[1]);
        };
        const sub = fn(a: i8, b: i8): i32 {
            let r = @subWithOverflow(a, b);
            return @as(i32, r[0]) * 10 + flag(r[1]);
        };
        const mul = fn(a: u16, b: u16): i32 {
            let r = @mulWithOverflow(a, b);
            return @as(i32, r[0]) * 10 + flag(r[1]);
        };
        const shl = fn(a: u8, b: u8): i32 {
            let r = @shlWithOverflow(a, b);
            return @as(i32, r[0]) * 10 + flag(r[1]);
        };
        const add_fits = add(200, 50);
        const add_wraps = add(200, 100);
        const sub_wraps = sub(-128, 1);
        const mul_wraps = mul(300, 300);
        const shl_fits = shl(3, 2);
        const shl_wraps = shl(129, 1);
    )")};
    CHECK(run.int_value("add_fits") == 2'500);
    CHECK(run.int_value("add_wraps") == 441);
    CHECK(run.int_value("sub_wraps") == 1'271);
    CHECK(run.int_value("mul_wraps") == 244'641);
    CHECK(run.int_value("shl_fits") == 120);
    CHECK(run.int_value("shl_wraps") == 21);

    CHECK(helpers::raised(R"(
        const shl = fn(a: u8, b: u8): bool { return @shlWithOverflow(a, b)[1]; };
        const v = shl(1, 8);
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A known slice's pointer has the slice's mutability") {
    const auto run{helpers::analyze_accepted(R"(
        const t = fn(): usize {
            let e: []mut usize = &.{};
            let s: []mut usize = @sliceFromPtr(e.ptr, 0uz);
            return s.len;
        };
        const len: i32 = @intCast(t());
    )")};
    CHECK(run.int_value("len") == 0);
}

TEST_CASE("A compile-time closure over an address reads what it points at when called") {
    const auto run{helpers::analyze_accepted(R"(
        const find = fn(arr: &[3]u32, eq: impl Fn(x: u32): bool): u32 {
            for (0..3) |i| { if (eq(arr[i])) return @intCast(i); }
            return 9;
        };
        const get = fn(arr: &[3]u32, q: &u32): u32 {
            return find(arr, fn(x: u32): bool { return x == *q; });
        };
        const S = struct {
            arr: [4]i32,
            const at = fn(&self, i: usize): i32 { return self.arr[i]; };
            const find = fn(&mut self, eq: impl Fn(item: i32): bool): i32 {
                let eq_index = fn(i: usize): bool { return eq(self.at(i)); };
                return if (eq_index(2)) 1 else 0;
            };
        };
        const each = fn(): u32 {
            let arr: [3]u32 = .{ 5, 6, 7 };
            let k0: u32 = 5;
            let k1: u32 = 6;
            let k2: u32 = 7;
            return get(&arr, &k0) * 100 + get(&arr, &k1) * 10 + get(&arr, &k2);
        };
        const through_self = fn(): i32 {
            let mut s: S = .{ .arr = .{ 1, 2, 3, 4 } };
            let want: i32 = 3;
            return s.find(fn(item: i32): bool { return item == want; });
        };
        const Box = fn(comptime T: type): type {
            return struct {
                const apply = fn(seed: u64, f: impl Fn(x: u64): T): T {
                    let wrapped = fn(x: u64): T { return f(x + seed); };
                    return wrapped(1);
                };
            };
        };
        const instances = fn(): u64 {
            const seed: u64 = 10;
            let wide = Box(u64).apply(seed, fn(x: u64): u64 { return x * 2; });
            let narrow = Box(u8).apply(seed, fn(x: u64): u8 { return @intCast(x); });
            return wide * 100 + narrow;
        };
        const indices: i32 = @intCast(each());
        const via_self = through_self();
        const per_instance: i64 = @intCast(instances());
    )")};
    CHECK(run.int_value("indices") == 12);
    CHECK(run.int_value("via_self") == 1);
    CHECK(run.int_value("per_instance") == 2'211);
}

TEST_CASE("`@comptimeSeed()` is the build's seed, the same everywhere in it") {
    constexpr std::string_view  SOURCE{R"(
        const half = fn(): u64 { return @comptimeSeed() >> 32; };
        const high: i64 = @intCast(half());
        const whole = @comptimeSeed();
        const same: i32 = if (whole == @comptimeSeed()) 1 else 0;
        pub const main = fn(): i32 { return @intCast(@comptimeSeed() & 0x7f); };
    )"};
    const helpers::analysis_run fixed{SOURCE};
    CHECK(fixed.int_value("high") == static_cast<i64>(sema::DEFAULT_COMPTIME_SEED >> 32U));
    CHECK(fixed.int_value("same") == 1);

    const helpers::analysis_run given{SOURCE, {.comptime_seed = 0x123456789abcdef0}};
    CHECK(given.int_value("high") == 0x12345678);
}

TEST_CASE("A call that calls itself with the same arguments is reported at once") {
    const auto source{GENERATE(as<std::string_view>{},
                               "const f = fn(n: i32): i32 { return f(n) * 10; };\n",
                               "const f = fn(comptime n: i32): i32 { return f(n) * 10; };\n")};
    CAPTURE(source);
    const helpers::analysis_run run{fmt::format("{}pub const X = f(1);\n", source)};
    CHECK(run.codes() == std::vector{error::COMPTIME_RECURSION_LIMIT_EXCEEDED});
    // Running into the limit has the same code
    CHECK(run.messages().front().contains("calls itself with the same arguments"));
}

TEST_CASE("A call with the same arguments ends when memory outside it has changed") {
    const helpers::analysis_run run{R"(
        const down = fn(left: &mut i32): i32 {
            if (left == 0) { return 0; }
            left -= 1;
            return 1 + down(left);
        };
        pub const X = blk: { let mut n: i32 = 4; break :blk down(&mut n); };
    )"};
    CHECK(run.int_value("X") == 4);
}

TEST_CASE("An element behind an undefined pointer is undefined") {
    const helpers::analysis_run run{
        "pub const f = fn(): i32 { const p: ^i32 = undefined; return p[0]; };\n"};
    CHECK(run.codes().empty());
}

TEST_CASE("A compile-time slice of what has no items says so") {
    const std::string_view value{GENERATE("0[..]", "true[0..1]")};
    INFO(value);
    const auto run{helpers::analyze_rejected(fmt::format("pub const x = {};", value))};
    CHECK(run.codes() == std::vector{sema::error::TYPE_MISMATCH});
    CHECK(fmt::format("{}", run.out().diagnostics).contains("Can only index slices"));
}

TEST_CASE("An unroll arm stops at the copy that has an error") {
    const auto codes{helpers::analyze_rejected(R"(
        const pick = fn(n: u3): i32 {
            return match (n) {
                unroll |x| => b: { let wrong: [x]u8 = true; _ = wrong; break :b 0; }
            };
        };
        pub const main = fn(): void { _ = pick(1); };
    )")
                         .codes()};
    CHECK(codes == std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("Unrolling goes on past an error that code which never runs can't have") {
    const auto loop{helpers::analyze_rejected(R"(
        pub const main = fn(): void {
            if (false) {
                comptime let mut i: usize = 0;
                unroll while (i < 2) : (i += 1) {
                    if comptime (i == 0) {
                        let big = @as(u8, 300);
                        _ = big;
                    } else {
                        let wrong: bool = i;
                        _ = wrong;
                    }
                }
            }
        };
    )")
                        .codes()};
    CHECK(loop == std::vector{sema::error::TYPE_MISMATCH});

    const auto arm{helpers::analyze_rejected(R"(
        const pick = fn(n: u1): i32 {
            if (false) {
                return match (n) {
                    unroll |x| => b: {
                        let big = @as(u8, 300);
                        let held: [x]u8 = .{};
                        _ = big;
                        _ = held;
                        break :b 0;
                    }
                };
            }
            return 1;
        };
        pub const main = fn(): void { _ = pick(1); };
    )")
                       .codes()};
    CHECK(arm == std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("An unrolled loop stops at a continuation that has an error") {
    const auto codes{helpers::analyze_rejected(R"(
        pub const main = fn(): void {
            comptime let mut i: usize = 0;
            unroll while (i < 8) : (i = true) {}
        };
    )")
                         .codes()};
    CHECK(codes == std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("An unrolled loop stops at the turn that has an error") {
    const auto codes{helpers::analyze_rejected(R"(
        pub const main = fn(): void {
            comptime let mut i: usize = 0;
            unroll while (i < 8) { let wrong: bool = i; _ = wrong; }
        };
    )")
                         .codes()};
    CHECK(codes == std::vector{sema::error::TYPE_MISMATCH});
}

} // namespace ghoti::tests
