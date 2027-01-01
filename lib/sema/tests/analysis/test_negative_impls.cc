#include <algorithm>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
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

// The line of the one note on the one `code` error `source` reports
[[nodiscard]] auto note_line(std::string_view source, error code) -> usize {
    const auto found{helpers::analysis_diagnostics(source)};
    const auto at{
        std::ranges::find_if(found.errors, [&](const auto& d) { return d.get_error() == code; })};
    REQUIRE(at != found.errors.end());
    REQUIRE(at->get_notes().size() == 1);
    return UNWRAP(at->get_notes()[0].at).span.start.line;
}

} // namespace

TEST_CASE("A negative impl says its target never implements the interface") {
    helpers::expect_accepted(R"(
const I = interface { pub const f = fn(&self): i32; };
const Never = struct { x: i32 };
const Does = struct { x: i32 };
const Silent = struct { x: i32 };

impl !I for Never {}
impl I for Does { pub const f = fn(&self): i32 { return self.x; }; }

comptime {
    @assert(!@implements(Never, I));
    @assert(@implements(Never, !I));
    @assert(@implements(Does, I));
    @assert(!@implements(Does, !I));
    // A type nothing was said of implements neither the interface nor its denial
    @assert(!@implements(Silent, I));
    @assert(!@implements(Silent, !I));
    @assert(!@implements(u8, !I));
}
pub const main = fn(): i32 { return (Does{ .x = 0 }).f(); };
)");
}

TEST_CASE("A negative impl takes parameters and a where clause like any impl") {
    helpers::expect_accepted(R"(
const I = interface { pub const f = fn(&self): i32; };
const Marked = interface { pub const mark = fn(&self): i32; };
const Box = fn(comptime T: type): type { return struct { value: T }; };
const Yes = struct { x: i32 };
const No = struct { x: i32 };

impl Marked for Yes { pub const mark = fn(&self): i32 { return self.x; }; }
impl(T: type) !I for T where T: Marked {}
impl(T: type) !Marked for Box(T) {}

comptime {
    @assert(@implements(Yes, !I));
    @assert(!@implements(No, !I));
    @assert(@implements(Box(u8), !Marked));
    @assert(@implements(Box(Yes), !Marked));
    @assert(!@implements(Box(u8), !I));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("The narrowest impl decides, whatever its sign") {
    SECTION("a negative impl exempts its types from a wider impl") {
        helpers::expect_accepted(R"(
const I = interface { pub const f = fn(&self): i32 { return 1; }; };
const Out = struct { x: i32 };
const In = struct { x: i32 };

impl(T: type) I for T {}
impl !I for Out {}

comptime {
    @assert(@implements(In, I));
    @assert(!@implements(Out, I));
    @assert(@implements(Out, !I));
}
pub const main = fn(): i32 { return (In{ .x = 0 }).f(); };
)");
    }

    SECTION("an impl is an exception inside a wider negative impl") {
        helpers::expect_accepted(R"(
const I = interface { pub const f = fn(&self): i32 { return 1; }; };
const Out = struct { x: i32 };
const In = struct { x: i32 };

impl(T: type) !I for T {}
impl I for In {}

comptime {
    @assert(@implements(In, I));
    @assert(!@implements(In, !I));
    @assert(@implements(Out, !I));
}
pub const main = fn(): i32 { return (In{ .x = 0 }).f(); };
)");
    }
}

TEST_CASE("Impls of opposite sign can't cover the same types") {
    SECTION("the same type") {
        rejects(R"(
const I = interface { pub const f = fn(&self): i32; };
const Foo = struct { x: i32 };
impl !I for Foo {}
impl I for Foo { pub const f = fn(&self): i32 { return self.x; }; }
pub const main = fn(): i32 { return 0; };
)",
                error::IMPL_CONTRADICTS_NEGATIVE,
                4,
                0);
    }

    SECTION("types neither covers alone") {
        rejects(R"(
const I = interface { pub const f = fn(&self): i32 { return 1; }; };
const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
impl(T: type) I for Pair(T, i32) {}
impl(U: type) !I for Pair(i32, U) {}
pub const main = fn(): i32 { return 0; };
)",
                error::IMPL_CONTRADICTS_NEGATIVE,
                4,
                0);
    }

    SECTION("a derive of the interface") {
        rejects(R"(
const D = interface { pub const f = fn(&self): i32 { return 1; }; };
const Inner = struct { y: i32 };
impl D for Inner {}
@[derive(D)]
const Foo = struct { x: Inner };
impl !D for Foo {}
pub const main = fn(): i32 { return 0; };
)",
                error::IMPL_CONTRADICTS_NEGATIVE,
                6,
                0);
    }
}

TEST_CASE("A type that never implements an interface can't implement one that requires it") {
    constexpr std::string_view source{R"(
const Base = interface { pub const b = fn(&self): i32; };
const Sub = interface : Base { pub const s = fn(&self): i32; };
const Foo = struct { x: i32 };
impl !Base for Foo {}
impl Sub for Foo { pub const s = fn(&self): i32 { return self.x; }; }
pub const main = fn(): i32 { return 0; };
)"};
    rejects(source, error::IMPL_CONTRADICTS_NEGATIVE, 5, 0);
    CHECK(note_line(source, error::IMPL_CONTRADICTS_NEGATIVE) == 4);

    // The requirement makes the denial reach the interface that has it
    helpers::expect_accepted(R"(
const Base = interface { pub const b = fn(&self): i32; };
const Sub = interface : Base { pub const s = fn(&self): i32; };
const Foo = struct { x: i32 };
impl !Base for Foo {}
comptime {
    @assert(@implements(Foo, !Sub));
    @assert(!@implements(Foo, Sub));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A derive of an interface that requires a negative impl asks for one") {
    constexpr std::string_view interfaces{R"(
const J = interface { const j = fn(&self): i32; };
const K = interface: !J { const k = fn(&self): i32 { return 4; }; };
const I = interface: K { const i = fn(&self): i32 { return 3; }; };
@[derive(I)] const S = struct {};
pub const main = fn(): i32 { let s: S = .{}; return s.i() + s.k(); };
)"};
    const auto source{[&](std::string_view impl) { return fmt::format("{}{}", interfaces, impl); }};

    helpers::expect_accepted(source("impl !J for S {}"));
    CHECK(helpers::raised(source(""), error::MISSING_REQUIRED_IMPL));
    CHECK(helpers::raised(source("impl J for S { const j = fn(&self): i32 { return 1; }; }"),
                          error::MISSING_REQUIRED_IMPL));
}

TEST_CASE("A bound a negative impl rules out points at that impl") {
    SECTION("a parameter's bound") {
        constexpr std::string_view source{R"(
const I = interface { pub const f = fn(&self): i32; };
const Foo = struct { x: i32 };
impl !I for Foo {}
const take = fn(x: &impl I): i32 { return x.f(); };
pub const main = fn(): i32 {
    let foo = Foo{ .x = 1 };
    return take(&foo);
};
)"};
        rejects(source, error::UNSATISFIED_BOUND, 7, 16);
        CHECK(note_line(source, error::UNSATISFIED_BOUND) == 3);
    }

    SECTION("a `dyn` of the interface") {
        constexpr std::string_view source{R"(
const I = interface { pub const f = fn(&self): i32; };
const Foo = struct { x: i32 };
impl !I for Foo {}
pub const main = fn(): i32 {
    let foo = Foo{ .x = 1 };
    let d: &dyn I = &foo;
    return d.f();
};
)"};
        rejects(source, error::TYPE_MISMATCH, 6, 4);
        CHECK(note_line(source, error::TYPE_MISMATCH) == 3);
    }
}

TEST_CASE("A negative impl's claim has to be one that can hold") {
    SECTION("not of a `dyn` of the interface itself") {
        rejects(R"(
const I = interface { pub const f = fn(&self): i32; };
impl !I for dyn I {}
pub const main = fn(): i32 { return 0; };
)",
                error::IMPL_CONTRADICTS_NEGATIVE,
                2,
                0);
    }

    SECTION("only an interface can be denied") {
        rejects(R"(
const Foo = struct { x: i32 };
const Bar = struct { x: i32 };
comptime { _ = @implements(Foo, !Bar); }
pub const main = fn(): i32 { return 0; };
)",
                error::TYPE_MISMATCH,
                3,
                32);
    }
}

TEST_CASE("A negative impl follows the orphan rule") {
    const auto found{helpers::analysis_diagnostics(
        R"(
import "other.gh" as other;
impl !other.I for other.Foreign {}
pub const main = fn(): i32 { return 0; };
)",
        {helpers::mock_file{.path   = "other.gh",
                            .source = "pub const I = interface { pub const f = fn(&self): i32; };\n"
                                      "pub const Foreign = struct { x: i32 };\n"}})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == error::ORPHAN_IMPL);
}

} // namespace ghoti::tests
