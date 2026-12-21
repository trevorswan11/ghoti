#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("@offsetOf gives a field's byte offset, as C's offsetof for an extern struct") {
    helpers::expect_accepted(R"(
        const Inner = extern struct { a: u8, b: u16 };
        const S = extern struct { a: u8, b: u32, c: u8, d: u64, e: Inner, f: [3]u8, g: u16 };
        comptime {
            @assert(@offsetOf(S, "a") == 0);
            @assert(@offsetOf(S, "b") == 4);
            @assert(@offsetOf(S, "c") == 8);
            @assert(@offsetOf(S, "d") == 16);
            @assert(@offsetOf(S, "e") == 24);
            @assert(@offsetOf(S, "f") == 28);
            @assert(@offsetOf(S, "g") == 32);
            @assert(@bitOffsetOf(S, "b") == 32);
            @assert(@offsetOf(Inner, "b") == 2);
        }
        const n: u8 = @offsetOf(S, "c");
    )");
}

TEST_CASE("@offsetOf follows packing and explicit alignment") {
    helpers::expect_accepted(R"(
        const Packed = extern packed struct { a: u8, b: u32, c: u16 };
        const Pack2 = extern packed struct { a: u8, @[align(2)] b: u32, @[align(2)] c: u64 };
        const Over = extern struct { a: u8, @[align(16)] b: u8, c: u8 };
        comptime {
            @assert(@offsetOf(Packed, "b") == 1);
            @assert(@offsetOf(Packed, "c") == 5);
            @assert(@offsetOf(Pack2, "b") == 2);
            @assert(@offsetOf(Pack2, "c") == 6);
            @assert(@offsetOf(Over, "b") == 16);
            @assert(@offsetOf(Over, "c") == 17);
        }
    )");
}

TEST_CASE("@offsetOf answers for tuples and unions") {
    helpers::expect_accepted(R"(
        const T = extern struct { u8, u32 };
        const U = extern union { a: u8, b: u64 };
        const Tagged = union(enum) { a: u64, b: u8 };
        comptime {
            @assert(@offsetOf(T, "0") == 0);
            @assert(@offsetOf(T, "1") == 4);
            @assert(@offsetOf(U, "a") == 0);
            @assert(@offsetOf(U, "b") == 0);
            @assert(@offsetOf(Tagged, "a") == @offsetOf(Tagged, "b"));
            @assert(@offsetOf(Tagged, "a") + 8 <= @sizeOf(Tagged));
        }
    )");
}

TEST_CASE("A bit-packed field has a bit offset and no byte offset") {
    helpers::expect_accepted(R"(
        const P = packed struct(u16) { lo: u3, mid: u5, hi: u8 };
        comptime {
            @assert(@bitOffsetOf(P, "lo") == 0);
            @assert(@bitOffsetOf(P, "mid") == 3);
            @assert(@bitOffsetOf(P, "hi") == 8);
        }
    )");
    CHECK(helpers::raised(R"(
        const P = packed struct(u16) { lo: u3, mid: u5, hi: u8 };
        const n = @offsetOf(P, "hi");
    )",
                          sema::error::ILLEGAL_PACKED_FIELD_ADDRESS));
}

TEST_CASE("@offsetOf refuses what has no such field") {
    const auto source{GENERATE("const S = struct { a: u8 }; const n = @offsetOf(S, \"b\");",
                               "const n = @offsetOf(u32, \"a\");",
                               "const S = struct { a: u8 }; const n = @bitOffsetOf(S, \"zz\");")};
    CAPTURE(source);
    CHECK(helpers::raised(source, sema::error::FIELD_NOT_FOUND));
}

TEST_CASE("A field can't be aligned below its type outside an 'extern packed struct' (#1167)") {
    const auto source{GENERATE("const S = extern struct { a: u8, @[align(1)] b: u32 };",
                               "const S = struct { a: u8, @[align(2)] b: u64 };",
                               "const S = extern struct { @[align(4)] p: ^u8 };")};
    CAPTURE(source);
    CHECK(helpers::raised(source, sema::error::ILLEGAL_ATTRIBUTE));

    // Raising it, restating it, and lowering it where fields are packed all mean something
    helpers::expect_accepted(R"(
        const Over = extern struct { a: u8, @[align(16)] b: u32 };
        const Same = struct { a: u8, @[align(4)] b: u32 };
        const Packed = extern packed struct { a: u8, @[align(2)] b: u32 };
        comptime {
            @assert(@offsetOf(Over, "b") == 16);
            @assert(@offsetOf(Same, "b") == 4);
            @assert(@offsetOf(Packed, "b") == 2);
        }
    )");
}

} // namespace ghoti::tests
