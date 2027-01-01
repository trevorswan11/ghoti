#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("@[target_features] adds CPU features to one function") {
    llvm::LLVMContext context;
    const auto        features_of{
        [&](std::string_view source, std::string_view triple, std::string_view fn) -> std::string {
            auto        ctx{helpers::program(source, {}, triple)};
            auto        llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
            const auto* llvm_fn{llvm_mod->getFunction(fn)};
            REQUIRE(llvm_fn);
            if (!llvm_fn->hasFnAttribute("target-features")) { return ""; }
            return llvm_fn->getFnAttribute("target-features").getValueAsString().str();
        }};

    constexpr std::string_view x86{R"(
        pub const wide = @[target_features(.avx2, .sse4_2)] fn(x: i32): i32 { return x; };
        pub const plain = fn(x: i32): i32 { return x; };
    )"};
    // LLVM spells `sse4_2` with a dot
    CHECK(features_of(x86, "x86_64-unknown-linux-gnu", "wide").contains("+avx2,+sse4.2"));
    CHECK(features_of(x86, "x86_64-unknown-linux-gnu", "plain").empty());
    CHECK(features_of(R"(
        pub const dot = @[target_features(.dotprod)] fn(x: i32): i32 { return x; };
    )",
                      "aarch64-unknown-linux-gnu",
                      "dot")
              .contains("+dotprod"));
}

TEST_CASE("@[target_features] takes only the target's CPU features") {
    CHECK(helpers::resolve_diags(R"(
        const f = @[target_features(1)] fn(): void {};
    )")
              .has_code(sema::error::ILLEGAL_ATTRIBUTE));
    // Another architecture's feature isn't one of the target's
    const auto neon{helpers::resolve_diags_for_target(R"(
        const f = @[target_features(.avx2)] fn(): void {};
    )",
                                                      "aarch64-unknown-linux-gnu")};
    CHECK(neon.has_code(sema::error::UNDECLARED_IDENTIFIER));
    CHECK(neon.messages.size() == 1);
}

namespace {

using sema::error;

// The `@[testing]` errors a test build of `source` reports
[[nodiscard]] auto testing_errors(std::string_view source) -> std::vector<error> {
    const helpers::analysis_run run{source, {.testing = true}};
    return run.codes();
}

} // namespace

TEST_CASE("A `@[testing]` function is used only by a test or another one (#1060)") {
    constexpr std::string_view HELPER{"@[testing] const helper = fn(): void { @expect(true); };\n"};
    const auto                 errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(test { helper(); })").empty());
    CHECK(errors(R"(
        @[testing] const outer = fn(): void { helper(); };
        test { outer(); }
    )")
              .empty());
    CHECK(errors(R"(
        const plain = fn(): void { helper(); };
        test { plain(); }
    )") == std::vector{error::TESTING_FN_OUTSIDE_TEST});
    // A test may pass it along or call it from a closure, nested ones included
    CHECK(errors(R"(test { let f = helper; f(); })").empty());
    CHECK(errors(R"(test { let c = fn(): void { helper(); }; c(); })").empty());
    CHECK(errors(R"(
        test {
            let outer = fn(): void { let inner = fn(): void { helper(); }; inner(); };
            outer();
        }
    )")
              .empty());
    CHECK(errors(R"(
        @[testing] const via = fn(): void { let c = fn(): void { helper(); }; c(); };
        test { via(); }
    )")
              .empty());
    CHECK(errors(R"(pub const main = fn(): void { let f = helper; f(); };)") ==
          std::vector{error::TESTING_FN_OUTSIDE_TEST});
    CHECK(errors(R"(pub const main = fn(): void { let c = fn(): void { helper(); }; c(); };)") ==
          std::vector{error::TESTING_FN_OUTSIDE_TEST});
}

TEST_CASE("A `@[testing]` function's defaults are left off from a test or another one") {
    constexpr std::string_view HELPER{
        "@[testing] const helper = fn(a: i32, b: i32 = 2): i32 { return a + b; };\n"};
    const auto errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(test { @expect(helper(1) == 3); })").empty());
    CHECK(errors(R"(
        @[testing] const outer = fn(): i32 { return helper(1); };
        test { @expect(outer() == 3); }
    )")
              .empty());
    CHECK(errors(R"(
        const plain = fn(): i32 { return helper(1); };
        test { _ = plain(); }
    )") == std::vector{error::TESTING_FN_OUTSIDE_TEST});
}

TEST_CASE("A generic `@[testing]` function run at compile time may call another (#883)") {
    constexpr std::string_view HELPER{
        "@[testing] const inner_g = fn(comptime T: type, x: T): T { return x + 1; };\n"};
    const auto errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(
        @[testing] const outer_g = fn(comptime T: type, x: T): T { return inner_g(T, x); };
        test { const c = outer_g(u64, 1); @expect(c == 2); }
    )")
              .empty());
    CHECK(errors(R"(
        @[testing] const outer_a = fn(x: auto): @TypeOf(x) { return inner_g(@TypeOf(x), x); };
        test { const c = outer_a(1u64); @expect(c == 2); }
    )")
              .empty());
    CHECK(errors(R"(
        const outer = @[testing] fn(comptime T: type, x: T): T { return inner_g(T, x); };
        test { const c = outer(u8, 1); @expect(c == 2); }
    )")
              .empty());

    // A plain generic run at compile time is still not a testing context
    CHECK(errors(R"(
        const plain_g = fn(comptime T: type, x: T): T { return inner_g(T, x); };
        test { const c = plain_g(u64, 1); @expect(c == 2); }
    )") == std::vector{error::TESTING_FN_OUTSIDE_TEST});
}

TEST_CASE("A test may name a `@[testing]` function as its subject (#729)") {
    constexpr std::string_view HELPER{"@[testing] const helper = fn(): i32 { return 1; };\n"};
    const auto                 errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(test helper { @expect(helper() == 1); })").empty());
    CHECK(errors(R"(test helper "named" { @expect(helper() == 1); })").empty());
    // Its body may take the function as a value, as any test may
    CHECK(errors(R"(test helper { let f = helper; @expect(f() == 1); })").empty());
}

TEST_CASE("A `const` naming a `@[testing]` function aliases it, keeping its restriction") {
    constexpr std::string_view HELPER{R"(
        @[testing] const helper = fn(): void { @expect(true); };
        pub const alias = helper;
    )"};
    const auto                 errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(test { alias(); })").empty());
    CHECK(errors(R"(
        const plain = fn(): void { alias(); };
        test { plain(); }
    )") == std::vector{error::TESTING_FN_OUTSIDE_TEST});
    CHECK(errors(R"(test { let f = alias; f(); })").empty());
    CHECK(errors(R"(const kept: [1]fn(): void = .{ helper }; test {})") ==
          std::vector{error::TESTING_FN_OUTSIDE_TEST});
}

TEST_CASE("A `@[testing]` declaration that isn't a function is only left out of other builds") {
    // Its uses are a non-test build's to reject, by its name being undeclared there
    CHECK(testing_errors(R"(
        @[testing] const N: i32 = 3;
        @[testing] const Pair = struct { a: i32 };
        @[testing] impl Pair {
            pub const sum = fn(self): i32 { return self.a + N; };
        }
        const plain = fn(): i32 { return N; };
        test { let p: Pair = .{ .a = plain() }; @expect(p.sum() == 6); }
    )")
              .empty());
}

TEST_CASE("Anything only test builds compile may use a `@[testing]` function") {
    constexpr std::string_view HELPER{"@[testing] const helper = fn(): i32 { return 1; };\n"};
    const auto                 errors{
        [&](std::string_view rest) { return testing_errors(fmt::format("{}{}", HELPER, rest)); }};
    CHECK(errors(R"(@[testing] const K = helper(); test { @expect(K == 1); })").empty());
    CHECK(errors(R"(
        @[testing] const P = struct { a: i32 };
        @[testing] impl P {
            pub const get = fn(self): i32 { return self.a + helper(); };
        }
        test { let p: P = .{ .a = 1 }; @expect(p.get() == 2); }
    )")
              .empty());
    CHECK(errors(R"(
        const run = fn(): i32 {
            @cfg(testing) {
                return helper();
            } else {
                return 0;
            }
        };
        test { @expect(run() == 1); }
    )")
              .empty());
    CHECK(errors(R"(const K = helper(); test { @expect(K == 1); })") ==
          std::vector{error::TESTING_FN_OUTSIDE_TEST});
}

TEST_CASE("An attribute's argument that only runtime knows is an error, generic function or not") {
    const std::string_view fn{GENERATE("fn(comptime T: type, a: T): T { return a; }; "
                                       "pub const g = fn(): i64 { return f(i64, 0); };",
                                       "fn(a: i32): i32 { return a; };")};
    INFO(fn);
    const auto runtime{helpers::analyze_rejected(
        fmt::format("extern const ask: fn(): i32; @[align(ask())] const f = {}", fn))};
    CHECK(runtime.codes() == std::vector{sema::error::ILLEGAL_ATTRIBUTE});
    CHECK(fmt::format("{}", runtime.out().diagnostics).contains("must be known at compile time"));

    const auto sliced{helpers::analyze_rejected(fmt::format("@[align(0[..])] const f = {}", fn))};
    CHECK(sliced.codes() == std::vector{sema::error::TYPE_MISMATCH});
}

} // namespace ghoti::tests
