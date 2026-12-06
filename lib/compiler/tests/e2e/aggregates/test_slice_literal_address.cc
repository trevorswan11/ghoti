#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`&.{...}` decays a const-evaluatable literal into a slice returned from a function") {
    CHECK(helpers::compile_and_run(R"(
        const get_slice = fn(): []i32 {
            return &.{1, 2, 3};
        };
        pub const main = fn(): i32 {
            let s = get_slice();
            if (s.len != 3uz) { return -1; }
            return s[0] + s[1] + s[2];
        };
    )") == 6);
}

TEST_CASE("`&.{...}` slice survives being returned past its originating call frame") {
    CHECK(helpers::compile_and_run(R"(
        const get_slice = fn(): []i32 {
            return &.{7, 8, 9};
        };
        const first = fn(s: []i32): i32 {
            return s[0];
        };
        pub const main = fn(): i32 {
            return first(get_slice());
        };
    )") == 7);
}

TEST_CASE("`&.{...}` works with runtime (non-constant) element values") {
    CHECK(helpers::compile_and_run(R"(
        const make = fn(x: i32, y: i32): []i32 {
            return &.{x, y, x + y};
        };
        pub const main = fn(): i32 {
            let s = make(10, 20);
            return s[0] + s[1] + s[2];
        };
    )") == 60);
}

TEST_CASE("`&.{...}` works as a direct call argument") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(s: []i32): i32 {
            return s[0] + s[1] + s[2];
        };
        pub const main = fn(): i32 {
            return sum(&.{1, 2, 3});
        };
    )") == 6);
}

TEST_CASE("`&.{...}` works for a local slice-typed decl") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let s: []i32 = &.{4, 5, 6};
            return s[0] + s[1] + s[2];
        };
    )") == 15);
}

TEST_CASE("`&mut .{...}` is rejected; the sugar only applies to a `const`-element slice") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let s: []mut i32 = &mut .{1, 2, 3};
            return s[0];
        };
    )");
}

TEST_CASE("Ordinary `^expr` on a real local variable is unaffected by the literal-decay sugar") {
    CHECK(helpers::compile_and_run(R"(
        const deref = fn(p: ^i32): i32 {
            return *p;
        };
        pub const main = fn(): i32 {
            let x: i32 = 42;
            return deref(^x);
        };
    )") == 42);
}

TEST_CASE("`^.{...}` is rejected in favor of `&.{...}`") {
    const auto diags{helpers::type_check_diags(R"(
        const take = fn(s: []i32): i32 { return s[0]; };
        pub const main = fn(): i32 { return take(^.{ 1, 2 }); };
    )")};
    CHECK(diags.message_contains("a slice literal is written `&.{ ... }`"));
}

TEST_CASE("`&.{...}` reports a missing or non-slice destination") {
    CHECK(helpers::type_check_diags("pub const main = fn(): i32 { const p = &.{ 1, 2 }; _ = p; "
                                    "return 0; };")
              .message_contains("`&.{ ... }` needs a slice type to take"));
    CHECK(helpers::type_check_diags("pub const main = fn(): i32 { const q: ^[2]i32 = &.{ 1, 2 }; "
                                    "return q[0]; };")
              .message_contains("`&.{ ... }` makes a slice, not a '^[2]i32'"));
    CHECK(helpers::type_check_diags("pub const main = fn(): i32 { const s: []mut i32 = &.{ 1, 2 "
                                    "}; return s[0]; };")
              .message_contains("the elements of `&.{ ... }` are constant"));
}

TEST_CASE("An empty `&.{}` is a mutable slice, but not a mutable sentinel slice") {
    CHECK(helpers::compile_and_run(R"(
        const none = fn(): []mut u32 { return &.{}; };
        pub const main = fn(): i32 {
            let mut s: []mut u32 = &.{};
            s = none();
            let r = none();
            if (@intFromPtr(r.ptr) == 0uz or @intFromPtr(r.ptr) % 4uz != 0uz) { return -1; }
            return @intCast(s.len + r.len);
        };
    )") == 0);
    CHECK(helpers::type_check_diags("pub const main = fn(): i32 { const s: [:0]mut u8 = &.{}; "
                                    "return @intCast(s.len); };")
              .message_contains("the elements of `&.{ ... }` are constant"));
}

TEST_CASE("A known empty slice's `.ptr` is a non-null aligned address") {
    CHECK(helpers::compile_and_run(R"(
        const empty = fn(): []u64 { return &.{}; };
        pub const main = fn(): i32 {
            const p = empty().ptr;
            if (@intFromPtr(p) == 0uz) { return -1; }
            return @intCast(@intFromPtr(p) % 8uz);
        };
    )") == 0);
}

} // namespace ghoti::tests
