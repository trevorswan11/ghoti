#include <fstream>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/gir/const_eval.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace bis = syntax::builtins;

TEST_CASE("@memcpy rejects a non-contiguous or immutable destination") {
    helpers::expect_diagnostics(
        R"(const f = fn(d: []u8, s: []u8): void { @memcpy(d, s); };)",
        sema::diagnostic{"'@memcpy' cannot write through an immutable destination; use a `mut` "
                         "slice or array",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 47UZ}});

    helpers::expect_diagnostics(
        R"(const f = fn(d: []mut u8, s: []u16): void { @memcpy(d, s); };)",
        sema::diagnostic{"'@memcpy' requires matching element types; the destination holds 'u8' "
                         "but the source holds 'u16'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 55UZ}});
}

TEST_CASE("@panic requires a compile-time-constant message") {
    helpers::expect_diagnostics(
        R"(const f = fn(m: []u8): void { @panic(m); };)",
        sema::diagnostic{"@panic message must be a compile-time-constant string",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 37UZ}});
}

TEST_CASE("Builtin function arity mismatch") {
    helpers::expect_diagnostics("const foo = @sizeOf();",
                                sema::diagnostic{"Builtin expects 1 arguments, found 0",
                                                 sema::error::ARITY_MISMATCH,
                                                 std::pair{0UZ, 12UZ}});
}

TEST_CASE("Const cast quick type checking") {
    helpers::expect_diagnostics(
        "const foo = @constCast(1);",
        sema::diagnostic{"Expected pointer, reference, slice, or array type; found 'comptime_int'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 23UZ}});
}

TEST_CASE("Other builtin quick type mismatch") {
    helpers::expect_diagnostics("const foo = @ptrFromInt(i32, 0xdeadbeefu64);",
                                sema::diagnostic{"Expected a pointer type; found 'i32'",
                                                 sema::error::TYPE_MISMATCH,
                                                 std::pair{0UZ, 24UZ}});

    helpers::expect_diagnostics(
        "const foo = @sliceFromPtr(1i32, 20UZ);",
        sema::diagnostic{"Expected a pointer-yielding expression; found 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 26UZ}});
}

TEST_CASE("Illegal @This usage") {
    helpers::expect_diagnostics(
        "@This();",
        sema::diagnostic{"@This() may only be used inside of structs, unions, and enums",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 5UZ}});
}

TEST_CASE("@setEvalRecursionLimit top-level placement produces error") {
    helpers::expect_diagnostics(
        "const bad = @setEvalRecursionLimit(50);",
        sema::diagnostic{"@setEvalRecursionLimit can only be used within a function scope",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 12UZ}});
}

TEST_CASE("@export rejects what it can't export") {
    helpers::expect_diagnostics(
        "let mut g: i32 = 1; @export(g, .{ .name = \"g\" });",
        sema::diagnostic{"'@export' expects a function declared with 'const', like "
                         "'@export(add, .{ .name = \"add\" })'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 28UZ}});
    helpers::expect_diagnostics(
        "const f = fn(): void {}; @export(f, .{ .name = \"\" });",
        sema::diagnostic{"An exported symbol name can't be empty or hold a zero byte",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 37UZ}});
}

TEST_CASE("@embed non-existent file produces sema error") {
    helpers::expect_diagnostics(
        R"(const data = @embed("/nonexistent/file/path/that/does/not/exist.txt");)",
        sema::diagnostic{
            "failed to read embedded file '/nonexistent/file/path/that/does/not/exist.txt'",
            sema::error::COMPTIME_EVALUATION_FAILED,
            std::pair{0UZ, 20UZ}});
}

TEST_CASE("@returnAddress builtin in sema") {

    SECTION("fails outside of a function") {
        helpers::expect_diagnostics(
            "const addr = @returnAddress();",
            sema::diagnostic{"@returnAddress() may only be used inside of a function",
                             sema::error::ILLEGAL_RETURN_ADDRESS_USAGE,
                             std::pair{0UZ, 27UZ}});
    }

    SECTION("fails with arguments") {
        helpers::expect_diagnostics(
            R"(pub const f = fn(): void {
                    _ = @returnAddress(42);
                };
            )",
            sema::diagnostic{"Builtin expects 0 arguments, found 1",
                             sema::error::ARITY_MISMATCH,
                             std::pair{1UZ, 24UZ}});
    }
}

} // namespace ghoti::tests
