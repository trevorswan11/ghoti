#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <gsl/span>

#include "compiler/sema/error.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Whether resolving `source` produced at least one diagnostic with the given error code.
[[nodiscard]] auto has_error(std::string_view source, sema::error code) -> bool {
    const auto [codes, _]{helpers::resolve_diags(source)};
    return std::ranges::contains(codes, code);
}

} // namespace

TEST_CASE("A dropped non-void call result is an error under --unused-result=error") {
    CHECK(has_error(R"(
        const make = fn(): i32 { return 7; };
        pub const main = fn(): i32 {
            make();
            return 0;
        };
    )",
                    sema::error::UNUSED_RESULT));
}

TEST_CASE("A dropped non-call value is an error") {
    const auto with_main{[](std::string_view body) {
        return fmt::format(R"(
            const make = fn(): i32 {{ return 7; }};
            pub const main = fn(): i32 {{
                let mut r: i32 = 3;
                {}
                return r;
            }};
        )",
                           body);
    }};

    SECTION("a comparison mistyped for a compound assignment") {
        const auto out{helpers::resolve_diags(with_main("r >= 1;"))};
        CHECK(std::ranges::contains(out.codes, sema::error::UNUSED_RESULT));
        CHECK(out.message_contains("result of this expression is unused; bind it, or `_ =` it"));
    }
    SECTION("arithmetic") { CHECK(has_error(with_main("r + 1;"), sema::error::UNUSED_RESULT)); }
    SECTION("a unary operator") { CHECK(has_error(with_main("-r;"), sema::error::UNUSED_RESULT)); }
    SECTION("a bare name") { CHECK(has_error(with_main("r;"), sema::error::UNUSED_RESULT)); }
    SECTION("a literal") { CHECK(has_error(with_main("5;"), sema::error::UNUSED_RESULT)); }
    SECTION("a call result in an arm of an unused if") {
        CHECK(has_error(with_main("if (r > 0) make();"), sema::error::UNUSED_RESULT));
    }
    SECTION("a value in an arm of an unused match") {
        CHECK(has_error(with_main("match (r) { 0 => r + 1, _ => r = 2, };"),
                        sema::error::UNUSED_RESULT));
    }
}

TEST_CASE("@[discardable] is rejected where it cannot apply") {
    SECTION("on a non-function declaration") {
        CHECK(has_error("@[discardable] const X: i32 = 3;", sema::error::ILLEGAL_ATTRIBUTE));
    }
    SECTION("on a function that returns void") {
        CHECK(has_error("@[discardable] const f = fn(): void {};", sema::error::ILLEGAL_ATTRIBUTE));
    }
    SECTION("on a void function literal") {
        CHECK(has_error("const f = @[discardable] fn(): void {};", sema::error::ILLEGAL_ATTRIBUTE));
    }
}

TEST_CASE("A compile-time branch used as a value inside an unused statement's block") {
    const auto with_main{[](std::string_view body) {
        return fmt::format(R"(
            const pick = fn(comptime flag: bool, v: i32): i32 {{
                let mut r: i32 = 0;
                {}
                return r;
            }};
            pub const main = fn(): i32 {{ return pick(true, 7) + pick(false, 7); }};
        )",
                           body);
    }};
    const auto ok{[](const std::string& source) { helpers::expect_accepted(source); }};

    SECTION("an if comptime bound by a let") {
        ok(with_main("if (v > 0) { let x = if comptime (flag) v + 1 else v; r = x; }"));
    }
    SECTION("a match comptime bound by a let") {
        ok(with_main(
            "if (v > 0) { let x = match comptime (flag) { true => v + 1, false => v }; r = x; }"));
    }
    SECTION("the live arm of an unused if comptime is still checked") {
        CHECK(has_error(with_main("if (v > 0) { if comptime (flag) v + 1 else v; }"),
                        sema::error::UNUSED_RESULT));
    }
}

TEST_CASE("@[discardable] on an interface member covers its implementations") {
    constexpr std::string_view shapes{R"(
        const Closer = interface {
            @[discardable] pub const close = fn(&self): i32;
            pub const size = fn(&self): i32;
        };
        const File = struct { fd: i32 };
        impl Closer for File {
            pub const close = fn(&self): i32 { return self.fd; };
            pub const size = fn(&self): i32 { return 0; };
        }
    )"};
    const auto                 with_main{[&](std::string_view body) {
        return fmt::format("{}\npub const main = fn(): i32 {{ {} return 0; }};", shapes, body);
    }};

    SECTION("through a dyn receiver") {
        helpers::expect_accepted(with_main(R"(
            const f: File = .{ .fd = 1 };
            const c: &dyn Closer = &f;
            c.close();
        )"));
    }
    SECTION("on the concrete implementation") {
        helpers::expect_accepted(with_main(R"(
            const f: File = .{ .fd = 1 };
            f.close();
        )"));
    }
    SECTION("through an impl-bound parameter") {
        helpers::expect_accepted(fmt::format(R"({}
            const shut = fn(c: impl Closer): void {{ c.close(); }};
            pub const main = fn(): i32 {{
                let f: File = .{{ .fd = 1 }};
                shut(&f);
                return 0;
            }};
        )",
                                             shapes));
    }
    SECTION("a member without the attribute stays must-use") {
        CHECK(has_error(with_main(R"(
            const f: File = .{ .fd = 1 };
            const c: &dyn Closer = &f;
            c.size();
        )"),
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a function-only attribute is rejected on an interface member") {
        CHECK(has_error(R"(
            const I = interface { @[inline(.always)] const f = fn(&self): i32; };
        )",
                        sema::error::ILLEGAL_ATTRIBUTE));
    }
}

TEST_CASE("@[discardable(<comptime bool>)] gates the discard behavior on the condition") {
    const auto ok{[](std::string_view body) { helpers::expect_accepted(body); }};

    SECTION("a true condition allows the drop") {
        ok(R"(
            const ON = true;
            @[discardable(ON)] const log = fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )");
    }
    SECTION("a false condition keeps the must-use error") {
        CHECK(has_error(R"(
            const OFF = false;
            @[discardable(OFF)] const log = fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )",
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a false condition on a function literal keeps the must-use error") {
        CHECK(has_error(R"(
            const log = @[discardable(false)] fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )",
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a non-boolean condition is an error") {
        CHECK(has_error("@[discardable(1 + 1)] const f = fn(): i32 { return 0; };",
                        sema::error::ILLEGAL_ATTRIBUTE));
    }
}

} // namespace ghoti::tests
