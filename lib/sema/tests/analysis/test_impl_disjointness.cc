#include <algorithm>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using sema::error;

auto rejects(std::string_view source, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(source, sema::diagnostic{code, std::pair{line, column}});
}

constexpr std::string_view INTERFACES{R"(
pub const Describe = interface { pub const describe = fn(&self): i32; };
pub const Number = interface { pub const num = fn(&self): i32 { return 1; }; };
pub const Text = interface { pub const text = fn(&self): i32 { return 2; }; };

impl(T: type) !Text for T where T: Number {}
impl(T: type) Describe for T where T: Number { pub const describe = fn(&self): i32 { return 10; }; }
impl(T: type) Describe for T where T: Text { pub const describe = fn(&self): i32 { return 20; }; }
)"};

} // namespace

TEST_CASE("Two impls with the same pattern stand when a negative impl keeps their bounds apart") {
    helpers::expect_accepted(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Number = interface { pub const num = fn(&self): i32 { return 1; }; };
const Text = interface { pub const text = fn(&self): i32 { return 2; }; };

impl(T: type) !Text for T where T: Number {}
impl(T: type) Describe for T where T: Number { pub const describe = fn(&self): i32 { return 10; }; }
impl(T: type) Describe for T where T: Text { pub const describe = fn(&self): i32 { return 20; }; }

const N = struct { x: i32 };
const S = struct { x: i32 };
impl Number for N {}
impl Text for S {}

pub const main = fn(): i32 { return (N{ .x = 0 }).describe() + (S{ .x = 0 }).describe(); };
)");
}

TEST_CASE("Without the negative impl the pair is a duplicate, and the error names the impl") {
    const auto found{helpers::analysis_diagnostics(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Number = interface { pub const num = fn(&self): i32 { return 1; }; };
const Text = interface { pub const text = fn(&self): i32 { return 2; }; };

impl(T: type) Describe for T where T: Number { pub const describe = fn(&self): i32 { return 10; }; }
impl(T: type) Describe for T where T: Text { pub const describe = fn(&self): i32 { return 20; }; }
pub const main = fn(): i32 { return 0; };
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == error::DUPLICATE_IMPL);
    CHECK(UNWRAP(found.errors[0].location()).line == 6);
    // The text of an impl to write is the product here, as a fix's would be
    CHECK(UNWRAP(found.errors[0].get_message())
              .contains("`impl(T: type) !Text for T where T: Number {}`"));
}

TEST_CASE("A bound and its own `!I` on the other impl keep the two apart with no negative impl") {
    helpers::expect_accepted(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };

impl(T: type) Describe for T where T: Send { pub const describe = fn(&self): i32 { return 10; }; }
impl(T: type) Describe for T where T: !Send { pub const describe = fn(&self): i32 { return 20; }; }

const A = struct { x: i32 };
const B = struct { x: i32 };
impl Send for A {}
impl !Send for B {}

pub const main = fn(): i32 { return (A{ .x = 0 }).describe() + (B{ .x = 0 }).describe(); };
)");
}

TEST_CASE("What a bound requires counts, and so does a real type the patterns meet at") {
    SECTION("a requirement of one side's bound that the other side rules out") {
        helpers::expect_accepted(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Base = interface { pub const base = fn(&self): i32 { return 1; }; };
const Sub = interface : Base { pub const sub = fn(&self): i32 { return 2; }; };
const Box = fn(comptime T: type): type { return struct { value: T }; };

impl(T: type) Describe for Box(T) where T: Sub { pub const describe = fn(&self): i32 { return 1; }; }
impl(T: type) Describe for Box(T) where T: !Base { pub const describe = fn(&self): i32 { return 2; }; }
pub const main = fn(): i32 { return 0; };
)");
    }

    SECTION("patterns that cross at a type one side's bound rules out") {
        helpers::expect_accepted(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Marked = interface { pub const mark = fn(&self): i32 { return 1; }; };
const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
const Plain = struct { x: i32 };
impl !Marked for Plain {}

impl(T: type) Describe for Pair(T, Plain) where T: Marked { pub const describe = fn(&self): i32 { return 1; }; }
impl(U: type) Describe for Pair(Plain, U) { pub const describe = fn(&self): i32 { return 2; }; }
pub const main = fn(): i32 { return 0; };
)");
    }

    SECTION("a type with no impl of the bound proves nothing, since it may gain one") {
        rejects(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Marked = interface { pub const mark = fn(&self): i32 { return 1; }; };
const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
const Plain = struct { x: i32 };

impl(T: type) Describe for Pair(T, Plain) where T: Marked { pub const describe = fn(&self): i32 { return 1; }; }
impl(U: type) Describe for Pair(Plain, U) { pub const describe = fn(&self): i32 { return 2; }; }
pub const main = fn(): i32 { return 0; };
)",
                error::DUPLICATE_IMPL,
                7,
                0);
    }
}

TEST_CASE("An exception inside the negative impl that makes a type meet both impls is reported") {
    SECTION("in one module, at the impl that is the exception") {
        const auto found{helpers::analysis_diagnostics(R"(
const Describe = interface { pub const describe = fn(&self): i32; };
const Number = interface { pub const num = fn(&self): i32 { return 1; }; };
const Text = interface { pub const text = fn(&self): i32 { return 2; }; };

impl(T: type) !Text for T where T: Number {}
impl(T: type) Describe for T where T: Number { pub const describe = fn(&self): i32 { return 10; }; }
impl(T: type) Describe for T where T: Text { pub const describe = fn(&self): i32 { return 20; }; }

const Both = struct { x: i32 };
impl Number for Both {}
impl Text for Both {}

comptime { _ = @implements(Both, Describe); }
pub const main = fn(): i32 { return 0; };
)")};
        REQUIRE(found.errors.size() == 1);
        const auto& reported{found.errors[0]};
        CHECK(reported.get_error() == error::IMPL_CONTRADICTS_NEGATIVE);
        CHECK(UNWRAP(reported.location()).line == 11);
        // The negative impl relied on, then both impls of the pair
        REQUIRE(reported.get_notes().size() == 3);
        CHECK(UNWRAP(reported.get_notes()[0].at).span.start.line == 5);
        CHECK(UNWRAP(reported.get_notes()[1].at).span.start.line == 6);
        CHECK(UNWRAP(reported.get_notes()[2].at).span.start.line == 7);
    }

    SECTION("across modules, in the module that wrote the exception") {
        const auto found{helpers::analysis_diagnostics(
            R"(
import "kinds.gh" as kinds;
const Both = struct { x: i32 };
impl kinds.Number for Both {}
impl kinds.Text for Both {}
comptime { _ = @implements(Both, kinds.Describe); }
pub const main = fn(): i32 { return 0; };
)",
            {helpers::mock_file{.path = "kinds.gh", .source = INTERFACES}})};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == error::IMPL_CONTRADICTS_NEGATIVE);
        CHECK(UNWRAP(found.errors[0].location()).line == 4);
    }

    SECTION("a type that keeps to one side is untouched by the exception elsewhere") {
        helpers::expect_accepted(
            R"(
import "kinds.gh" as kinds;
const One = struct { x: i32 };
impl kinds.Number for One {}
pub const main = fn(): i32 { return (One{ .x = 0 }).describe(); };
)",
            {helpers::mock_file{.path = "kinds.gh", .source = INTERFACES}});
    }
}

} // namespace ghoti::tests
