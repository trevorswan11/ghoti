#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "ghoti/config.h"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A non-C-ABI integer width is rejected in an extern struct field") {
    helpers::expect_diagnostics(
        "const S = extern struct { a: u100 };",
        sema::diagnostic{"extern struct field 'a' has type 'u100', which has no C ABI "
                         "representation; extern signatures accept 8/16/32/64-bit integers, "
                         "usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 29UZ}});
}

TEST_CASE("An extern declaration can't take or give a compile-time-only type") {
    const auto [decl, offender]{GENERATE(table<std::string_view, std::string_view>({
        {R"(extern("c", "calloc") const calloc: fn(n: usize, size: comptime_int): ^mut u8;
            pub const f = fn(): void { _ = calloc(1uz, 4uz); };)",
         "comptime_int"},
        {R"(extern("c", "g") const g: fn(n: i32): type;)", "type"},
        {R"(extern("c", "x") let x: comptime_float;)", "comptime_float"},
        {"const S = extern struct { a: comptime_int };", "comptime_int"},
    }))};
    const auto diags{helpers::type_check_diags(decl)};
    CHECK(std::ranges::contains(diags.codes, sema::error::TYPE_MISMATCH));
    CHECK(diags.message_contains(
        fmt::format("'{}' only exists at compile time, so it has no C ABI representation",
                    offender)));
}

TEST_CASE("A non-C-ABI integer width is rejected in an extern union field") {
    helpers::expect_diagnostics(
        "const U = extern union { b: u7 };",
        sema::diagnostic{"extern union field 'b' has type 'u7', which has no C ABI "
                         "representation; extern signatures accept 8/16/32/64-bit integers, "
                         "usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 28UZ}});
}

TEST_CASE("A non-C-ABI parameter width is rejected in an extern fn signature") {
    helpers::expect_diagnostics(
        "extern const foo: fn(x: u3): void;",
        sema::diagnostic{"'fn(u3): void' has no C ABI representation; extern signatures accept "
                         "8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 18UZ}});
}

TEST_CASE("A non-C-ABI return width is rejected in an extern fn signature") {
    helpers::expect_diagnostics(
        "extern const bar: fn(): i17;",
        sema::diagnostic{"'fn(): i17' has no C ABI representation; extern signatures accept "
                         "8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 18UZ}});
}

TEST_CASE("f16 is rejected on an extern global") {
    helpers::expect_diagnostics(
        "extern let mut g: f16;",
        sema::diagnostic{"'f16' has no C ABI representation; extern signatures accept "
                         "8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 18UZ}});
}

TEST_CASE("f128 is rejected on an extern global") {
    helpers::expect_diagnostics(
        "extern let mut g: f128;",
        sema::diagnostic{"'f128' has no C ABI representation; extern signatures accept "
                         "8/16/32/64-bit integers, usize/isize, bool, f32, f64, and f80 on x86",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 18UZ}});
}

TEST_CASE("C-ABI extern signatures and aggregates are accepted") {
    helpers::expect_accepted("extern const ok: fn(x: u32, y: usize, z: isize): f64;");
    helpers::expect_accepted("const S = extern struct { a: i64, b: bool };");
#if GHOTI_ASM_HOST_X86_64
    helpers::expect_accepted("extern const with_f80: fn(x: f80): void;");
#endif
}

namespace {

// A target whose C ABI lowering ghoti doesn't model
constexpr std::string_view UNmodelED{"mips-unknown-linux-gnu"};

constexpr std::string_view PAIR{"const S = extern struct { a: i32, b: i32 };\n"};

auto check_unmodeled_rejection(std::string_view body, std::string_view message) -> void {
    const auto  source{fmt::format("{}{}", PAIR, body)};
    const auto  found{helpers::analysis_diagnostics(source, {}, UNmodelED)};
    const auto& diags{found.errors};
    REQUIRE_FALSE(diags.empty());
    CHECK(diags[0].get_error() == sema::error::UNSUPPORTED_TARGET);
    CHECK(diags[0].get_message().value_or("") == message);
}

[[nodiscard]] auto unmodeled_message(std::string_view signature, std::string_view offender)
    -> std::string {
    return fmt::format("'{}' passes '{}' by value, but ghoti doesn't know how C passes aggregates "
                       "on 'mips-unknown-linux-gnu' yet; pass a pointer to it instead",
                       signature,
                       offender);
}

} // namespace

TEST_CASE("Unmodeled targets reject aggregates passed by value to or from C") {
    check_unmodeled_rejection("extern const take: fn(s: S): i32;",
                              unmodeled_message("fn(S): i32", "S"));
    check_unmodeled_rejection("extern const give: fn(): S;", unmodeled_message("fn(): S", "S"));
    check_unmodeled_rejection("extern const write: fn(bytes: []u8): void;",
                              unmodeled_message("fn([]u8): void", "[]u8"));
    check_unmodeled_rejection("export const take = fn(s: S): i32 { return s.a; };",
                              unmodeled_message("extern fn(S): i32", "S"));
    check_unmodeled_rejection("const take = fn(s: S) callconv(.c): i32 { return s.a; };\n"
                              "@export(take, .{ .name = \"take\" });",
                              unmodeled_message("extern fn(S): i32", "S"));
    check_unmodeled_rejection(
        "const apply = fn(cb: extern fn(s: S): i32): i32 { _ = cb; return 0; };",
        unmodeled_message("extern fn(S): i32", "S"));
}

} // namespace ghoti::tests
