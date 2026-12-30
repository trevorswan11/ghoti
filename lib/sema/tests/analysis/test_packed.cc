#include <catch2/catch_test_macros.hpp>

#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("a non-packable field is rejected in a bit-packed packed struct") {
    CHECK(helpers::raised("const S = packed struct { a: []i32 };",
                          sema::error::ILLEGAL_PACKED_FIELD));
    CHECK(helpers::raised("const S = packed struct { a: fn(): void };",
                          sema::error::ILLEGAL_PACKED_FIELD));
}

TEST_CASE("alignas on a bit-packed packed struct field is rejected") {
    CHECK(helpers::raised("const S = packed struct { @[align(4)] a: u8, b: u8 };",
                          sema::error::ILLEGAL_PACKED_FIELD));
}

TEST_CASE("a bit-packed packed aggregate may be as wide as the widest integer (#893)") {
    helpers::expect_accepted("const S = packed struct { a: u100, b: u100 };");
    helpers::expect_accepted("const S = packed struct { a: u65000, b: u535 };");
    CHECK(helpers::raised("const S = packed struct { a: u65535, b: bool };",
                          sema::error::ILLEGAL_PACKED_FIELD));
}

TEST_CASE("a packed aggregate's declared backing integer is checked against its fields (#901)") {
    helpers::expect_accepted(R"(
        const S = packed struct(u8) { a: u3, b: u5 };
        const I = packed struct(i9) { a: bool, b: u8 };
        const U = packed union(u16) { a: u16, b: u3 };
        const T = u8;
        const A = packed struct(T) { a: u4, b: u4 };
    )");
    CHECK(helpers::raised("const S = packed struct(u16) { a: u3, b: u5 };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const S = packed struct(u4) { a: u3, b: u5 };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const U = packed union(u8) { a: u16, b: u3 };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const S = packed struct(f32) { a: u32 };", sema::error::TYPE_MISMATCH));
    CHECK(
        helpers::raised("const S = packed struct(usize) { a: u64 };", sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const U = packed union(void) { a: u8 };", sema::error::TYPE_MISMATCH));
}

TEST_CASE("taking the address of a bit-packed packed struct field is rejected") {
    CHECK(helpers::raised(R"(
        const S = packed struct { a: u3, b: u5 };
        pub const main = fn(): i32 {
            let mut s: S = .{ .a = 1, .b = 2 };
            let p = &s.a;
            return 0;
        };
    )",
                          sema::error::ILLEGAL_PACKED_FIELD_ADDRESS));
}

TEST_CASE("packable fields are accepted in a bit-packed packed struct") {
    helpers::expect_accepted(R"(
        const C = enum : u2 { A = 0, B = 1 };
        const Inner = packed struct { x: u4, y: u4 };
        const S = packed struct { on: bool, c: C, n: u5, inner: Inner, p: ^i32 };
    )");
}

// An `extern packed struct` keeps C layout, so `alignas` and larger widths stay legal.
TEST_CASE("extern packed struct is not bit-packed and keeps its relaxed rules") {
    helpers::expect_accepted(
        "const S = extern packed struct { @[align(4)] a: i32, b: u8, c: i32 };");
}

TEST_CASE("packed union accepts packable fields and rejects the rest") {
    helpers::expect_accepted("const U = packed union { a: u8, b: u3, f: f16, p: ^i32 };");
    CHECK(helpers::raised("const U = packed union { a: u8, b: []i32 };",
                          sema::error::ILLEGAL_PACKED_FIELD));
    CHECK(helpers::raised("const U = packed union { @[align(4)] a: u8, b: u3 };",
                          sema::error::ILLEGAL_PACKED_FIELD));
    helpers::expect_accepted("const U = packed union { a: u200, b: u8 };");
    CHECK(helpers::raised("const U = packed union { a: [2]u40000, b: u8 };",
                          sema::error::ILLEGAL_PACKED_FIELD));
}

TEST_CASE("taking the address of a bit-packed union field is rejected") {
    CHECK(helpers::raised(R"(
        const U = packed union { a: u8, b: u3 };
        pub const main = fn(): i32 {
            let mut u: U = .{ .a = 1 };
            let p = &u.a;
            return 0;
        };
    )",
                          sema::error::ILLEGAL_PACKED_FIELD_ADDRESS));
}

namespace {

constexpr std::string_view TWO_POINTERS{"const S = packed struct { p1: ^u8, p2: ^u8, tail: u1 };"};

} // namespace

TEST_CASE("packed struct pointer field sizing uses the real 32-bit target pointer width") {
    helpers::expect_accepted(TWO_POINTERS, {}, "armv7-unknown-linux-gnueabihf");
}

TEST_CASE("packed struct pointer field sizing uses the real 64-bit target pointer width") {
    // Two 64-bit pointers and a bit fill 129 bits, past what a 32-bit target's would
    helpers::expect_accepted(TWO_POINTERS, {}, "x86_64-unknown-linux-gnu");
}

TEST_CASE("An array in a packed struct is copied out before it is sliced") {
    constexpr std::string_view packed{"const P = packed struct { k: u3, b: [2]u8 };"};
    CHECK(helpers::raised(
        fmt::format("{} pub const main = fn(): i32 {{ let p: P = .{{ .k = 1, .b = .{{ 2, 3 }} }};"
                    "let s = p.b[..]; return s[1]; }};",
                    packed),
        sema::error::ILLEGAL_PACKED_FIELD_ADDRESS));
}

TEST_CASE("What a packed struct's pointer leads to is sliced as ever") {
    CHECK(helpers::type_check_diags("const P = packed struct { p: ^u8, k: u8 };"
                                    "pub const main = fn(): i32 { let bs = [_]u8{ 4, 5 };"
                                    "let s: P = .{ .p = ^bs[0], .k = 1 }; return s.p[0..2][1]; };")
              .codes.empty());
}

} // namespace ghoti::tests
