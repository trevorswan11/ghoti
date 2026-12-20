#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view PROGRAM{R"(
    const Big = struct { a: [64]u64, b: u64 };
    const Pair = struct { l: Big, r: Big };

    const build = fn(x: u64): Big {
        let mut r: Big = .{ .a = undefined, .b = 0 };
        r.b = x;
        return r;
    };
    const lit = fn(x: u64): Big { return .{ .a = @splat(x), .b = x }; };
    const chain = fn(x: u64): Big { return build(x); };
    const pair = fn(x: u64): Pair { return .{ .l = build(x), .r = lit(x) }; };
    const use = fn(x: u64): u64 {
        let v = chain(x);
        return v.b;
    };
    const fill = fn(x: u8): u8 {
        let mut g: [64]u8 = @splat(x);
        g[1] = 2;
        return g[0] + g[1];
    };
)"};

[[nodiscard]] auto count(std::string_view text, std::string_view part) -> usize {
    usize n{0};
    for (auto at{text.find(part)}; at != std::string_view::npos; at = text.find(part, at + 1)) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("a call a `let` binds writes its result into the binding") {
    auto       ctx{helpers::checked_program(PROGRAM)};
    const auto use{helpers::dump_named_fn(*ctx, "use")};
    CHECK(use.contains("call @chain("));
    CHECK(use.contains(") -> %"));
    CHECK_FALSE(use.contains("= call @chain("));
}

TEST_CASE("`return f()` hands the result slot on, and a returned literal is built in it") {
    auto ctx{helpers::checked_program(PROGRAM)};

    const auto chain{helpers::dump_named_fn(*ctx, "chain")};
    CHECK(chain.contains(") -> result"));
    CHECK(chain.contains(" result\n"));

    const auto lit{helpers::dump_named_fn(*ctx, "lit")};
    CHECK(lit.contains(" result\n"));
    CHECK_FALSE(lit.contains("alloca struct"));
}

TEST_CASE("a literal's fields from calls are written where the literal is built") {
    auto       ctx{helpers::checked_program(PROGRAM)};
    const auto pair{helpers::dump_named_fn(*ctx, "pair")};
    CHECK(count(pair, ") -> %") == 2);
    CHECK_FALSE(pair.contains("= call"));
    CHECK(pair.contains(" result, 0"));
    CHECK(pair.contains(" result, 1"));
}

TEST_CASE("a splat a `let` binds is filled where the binding is") {
    auto       ctx{helpers::checked_program(PROGRAM)};
    const auto fill{helpers::dump_named_fn(*ctx, "fill")};
    CHECK(count(fill, "alloca [64]") == 1);
}

} // namespace ghoti::tests
