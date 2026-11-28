#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("a `type` parameter without `comptime` is an error") {
    helpers::expect_diagnostics(
        "const f = fn(t: type): i32 { _ = t; return 0; };",
        sema::diagnostic{"A parameter of type 'type' must be written 'comptime t: type'",
                         sema::error::TYPE_PARAM_NOT_COMPTIME,
                         std::pair{0UZ, 13UZ}});
    helpers::expect_diagnostics(
        "const f = fn(comptime a: type, b: type): i32 { return 0; };",
        sema::diagnostic{"A parameter of type 'type' must be written 'comptime b: type'",
                         sema::error::TYPE_PARAM_NOT_COMPTIME,
                         std::pair{0UZ, 31UZ}});
}

TEST_CASE("`comptime` on a parameter typed by an earlier generic type param isn't redundant") {
    helpers::expect_accepted(
        "const Point = fn(comptime T: type, comptime default_z: T): type { return T; };");
}

TEST_CASE("a `var` binding cannot hold a `type` value") {
    const auto mutable_type_diag = [](usize col) {
        return sema::diagnostic{"a 'type' value cannot be stored in a 'let' or 'let mut' binding; "
                                "use 'const' instead",
                                sema::error::MUTABLE_TYPE_BINDING,
                                std::pair{0UZ, col}};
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
    const auto mutable_holder_diag = [](std::string_view type_name, usize col) {
        return sema::diagnostic{
            fmt::format("a value of type '{}' holds 'type's and only exists at compile time, so it "
                        "cannot be stored in a 'let' or 'let mut' binding; use 'const' instead",
                        type_name),
            sema::error::MUTABLE_TYPE_BINDING,
            std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("let mut ts = [_]type{ i32, u8 };",
                                mutable_holder_diag("[2]type", 0));
    helpers::expect_diagnostics("let ts = [_]type{ i32, u8 };", mutable_holder_diag("[2]type", 0));
    helpers::expect_diagnostics("let mut ts: [2]type = undefined;",
                                mutable_holder_diag("[2]type", 0));
    helpers::expect_diagnostics("const S = struct { t: type }; let mut s = S{ .t = i32 };",
                                mutable_holder_diag("S", 30));

    helpers::expect_accepted("const ts = [_]type{ i32, u8 };");
    helpers::expect_accepted("const ts = [_]type{ i32, u8 };");
    helpers::expect_accepted("const ts: [2]type = .{ i32, u8 };");
    helpers::expect_accepted("const ts: []type = ^.{ i32, u8 };");
    helpers::expect_accepted("const S = struct { t: type }; const s = S{ .t = i32 };");
}

} // namespace ghoti::tests
