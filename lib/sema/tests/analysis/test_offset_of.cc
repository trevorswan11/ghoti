#include <algorithm>
#include <array>
#include <string_view>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/types.hh>

#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/int128.hh"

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

TEST_CASE("A plain struct's fields are sorted by alignment, ties in declaration order (#1383)") {
    helpers::expect_accepted(R"(
        const S = struct { a: u8, b: u64, c: u8, d: u32, e: u8 };
        const T = struct { u8, u64, u8 };
        const Aligned = struct { a: u8, @[align(16)] b: u8, c: u32 };
        comptime {
            @assert(@sizeOf(S) == 16 and @alignOf(S) == 8);
            @assert(@offsetOf(S, "b") == 0);
            @assert(@offsetOf(S, "d") == 8);
            @assert(@offsetOf(S, "a") == 12);
            @assert(@offsetOf(S, "c") == 13);
            @assert(@offsetOf(S, "e") == 14);
            @assert(@sizeOf(T) == 16 and @offsetOf(T, "1") == 0 and @offsetOf(T, "2") == 9);
            @assert(@offsetOf(Aligned, "b") == 0 and @offsetOf(Aligned, "c") == 4);
            @assert(@sizeOf(Aligned) == 16);
        }
    )");
}

TEST_CASE("A layout seed shuffles default-layout structs, the same way for the same seed (#1383)") {
    constexpr std::string_view source{R"(
        const S = struct { a: u8, b: u64, c: u8, d: u16 };
        @[layout(.declared)] const D = struct { a: u8, b: u64 };
        const size = @sizeOf(S);
        const a = @offsetOf(S, "a");
        const b = @offsetOf(S, "b");
        const c = @offsetOf(S, "c");
        const d = @offsetOf(S, "d");
        const declared = @offsetOf(D, "b") + @sizeOf(D);
    )"};
    const auto                 layout_of{[&](u64 seed) {
        const helpers::analysis_run run{source, {.layout_seed = seed}};
        REQUIRE(run.out().succeeded());
        CHECK(run.int_value("declared") == 24);
        const std::array offsets{
            run.int_value("a"), run.int_value("b"), run.int_value("c"), run.int_value("d")};
        CHECK(offsets[1] % 8 == 0);
        CHECK(offsets[3] % 2 == 0);
        CHECK(std::ranges::all_of(offsets, [&](i128 at) { return at < run.int_value("size"); }));
        return offsets;
    }};

    ankerl::unordered_dense::set<std::array<i128, 4>> seen;
    for (u64 seed{1}; seed <= 16; ++seed) { seen.insert(layout_of(seed)); }
    CHECK(seen.size() > 1);
    CHECK(layout_of(7) == layout_of(7));
}

TEST_CASE("`extern`, `packed` and `@[layout(.declared)]` structs keep declaration order (#1383)") {
    helpers::expect_accepted(R"(
        @[layout(.declared)] const Declared = struct { a: u8, b: u64, c: u8, d: []u8 };
        @[layout(.auto)] const Auto = struct { a: u8, b: u64, c: u8 };
        const Ext = extern struct { a: u8, b: u64, c: u8 };
        const Tup = extern struct { u8, u64, u8 };
        comptime {
            @assert(@sizeOf(Declared) == 40 and @offsetOf(Declared, "b") == 8);
            @assert(@offsetOf(Declared, "c") == 16 and @offsetOf(Declared, "d") == 24);
            @assert(@sizeOf(Auto) == 16);
            @assert(@sizeOf(Ext) == 24 and @offsetOf(Ext, "c") == 16);
            @assert(@sizeOf(Tup) == 24);
        }
    )");
}

TEST_CASE("`@[layout(...)]` takes `.auto` or `.declared` on a struct declaration (#1383)") {
    const auto source{GENERATE("@[layout(.extern)] const S = struct { a: u8 };",
                               "@[layout(.packed)] const S = struct { a: u8 };",
                               "@[layout(.declared)] const E = enum { a, b };",
                               "@[layout(.declared)] const T = struct { u8, u64 };")};
    CAPTURE(source);
    CHECK(helpers::resolve_diags(source).has_code(sema::error::ILLEGAL_ATTRIBUTE));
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
        @[layout(.declared)] const Same = struct { a: u8, @[align(4)] b: u32 };
        const Packed = extern packed struct { a: u8, @[align(2)] b: u32 };
        comptime {
            @assert(@offsetOf(Over, "b") == 16);
            @assert(@offsetOf(Same, "b") == 4);
            @assert(@offsetOf(Packed, "b") == 2);
        }
    )");
}

} // namespace ghoti::tests
