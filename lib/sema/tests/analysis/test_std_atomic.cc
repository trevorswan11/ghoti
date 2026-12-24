#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// The errors of a `main` that runs `body` with std imported
[[nodiscard]] auto codes_of(std::string_view body) -> std::vector<error> {
    return helpers::codes_with_std(
        fmt::format("import std;\nconst S = struct {{ x: u32 }};\nconst E = enum {{ a, b }};\n"
                    "pub const main = fn(): i32 {{\n{}\n    return 0;\n}};\n",
                    body));
}

} // namespace

TEST_CASE("std.Atomic takes each kind of value it has an instruction for") {
    CHECK(codes_of(R"(
    let a: std.Atomic(u8) = .new(1);
    let b: std.Atomic(i64) = .new(-1);
    let c: std.Atomic(usize) = .new(0);
    let d: std.Atomic(bool) = .new(true);
    let e: std.Atomic(E) = .new(.a);
    let f: std.Atomic(f32) = .new(1.5);
    let g: std.Atomic(^S) = .new(@ptrFromInt(^S, 8));
    _ = a.fetch_add(1, .relaxed);
    _ = b.fetch_min(2, .acq_rel);
    _ = c.fetch_nand(3, .seq_cst);
    _ = d.fetch_xor(true, .release);
    _ = e.swap(.b, .acquire);
    _ = f.fetch_sub(0.5, .seq_cst);
    _ = g.fetch_add(1, .seq_cst);
    std.atomic.spin_loop_hint();)")
              .empty());
}

TEST_CASE("std.Atomic refuses a value with no atomic width") {
    const auto type{GENERATE(as<std::string_view>{}, "S", "[2]u8", "[]u8", "u24", "u7", "f80")};
    CAPTURE(type);
    const auto codes{
        codes_of(fmt::format("    let a: std.Atomic({}) = undefined;\n    _ = &a;", type))};
    REQUIRE_FALSE(codes.empty());
    CHECK(codes.front() == error::COMPILE_ERROR_REACHED);
}

TEST_CASE("std.Atomic refuses an operation its value has no meaning for") {
    const auto call{
        GENERATE(as<std::string_view>{},
                 "let a: std.Atomic(bool) = .new(true); _ = a.fetch_add(true, .seq_cst);",
                 "let a: std.Atomic(bool) = .new(true); _ = a.fetch_max(true, .seq_cst);",
                 "let a: std.Atomic(E) = .new(.a); _ = a.fetch_or(.b, .seq_cst);",
                 "let a: std.Atomic(f64) = .new(1); _ = a.fetch_and(1, .seq_cst);",
                 "let a: std.Atomic(f64) = .new(1); _ = a.fetch_nand(1, .seq_cst);",
                 "let a: std.Atomic(^S) = .new(@ptrFromInt(^S, 8)); "
                 "_ = a.fetch_xor(@ptrFromInt(^S, 8), .seq_cst);")};
    CAPTURE(call);
    const auto codes{codes_of(call)};
    REQUIRE_FALSE(codes.empty());
    CHECK(codes.front() == error::COMPILE_ERROR_REACHED);
}

TEST_CASE("std.Atomic checks each operation's memory order at the call") {
    const auto call{GENERATE(as<std::string_view>{},
                             "_ = a.load(.release);",
                             "a.store(1, .acquire);",
                             "_ = a.compare_exchange(1, 2, .relaxed, .seq_cst);",
                             "_ = a.compare_exchange_weak(1, 2, .seq_cst, .release);")};
    CAPTURE(call);
    const auto codes{codes_of(fmt::format("    let a: std.Atomic(u32) = .new(1);\n    {}", call))};
    REQUIRE_FALSE(codes.empty());
    CHECK(codes.front() == error::TYPE_MISMATCH);
}

TEST_CASE("std.Atomic is never copied, and never a `const`") {
    CHECK(codes_of("    let a: std.Atomic(u32) = .new(1);\n    let b = a;\n    _ = &b;") ==
          std::vector{error::MOVE_ONLY_COPY});
    CHECK(codes_of("    let a: std.Atomic(u32) = .new(1);\n"
                   "    let f = fn(): u32 { return a.load(.relaxed); };\n    _ = f();") ==
          std::vector{error::MOVE_ONLY_COPY});
    CHECK(codes_of("    const a: std.Atomic(u32) = .new(1);\n    _ = &a;") ==
          std::vector{error::CONST_HOLDS_MUTABLE_FIELD});
}

} // namespace ghoti::tests
