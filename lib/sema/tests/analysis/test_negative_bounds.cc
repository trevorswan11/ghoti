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

} // namespace

TEST_CASE("`!I` in a bound is met by a type a negative impl covers") {
    helpers::expect_accepted(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const Show = interface { pub const show = fn(&self): i32; };
const Handle = struct { x: i32 };
const Plain = struct { x: i32 };
const Sendable = struct { x: i32 };

impl !Send for Handle {}
impl Send for Sendable {}
impl Show for Handle { pub const show = fn(&self): i32 { return self.x; }; }
impl Show for Plain { pub const show = fn(&self): i32 { return self.x; }; }

const pinned = fn(comptime T: type): i32 where T: !Send { return 7; };
const park = fn(x: &impl (Show + !Send)): i32 { return x.show(); };

// An impl only for types that never send
const Local = interface { pub const here = fn(&self): i32 { return 3; }; };
impl(T: type) Local for T where T: !Send {}

comptime {
    @assert(@implements(Handle, Local));
    @assert(!@implements(Plain, Local));
    @assert(!@implements(Sendable, Local));
}
pub const main = fn(): i32 {
    let h = Handle{ .x = 2 };
    return pinned(Handle) + park(&h) + h.here();
};
)");
}

TEST_CASE("A type with no negative impl doesn't meet `!I`, whether or not it implements `I`") {
    SECTION("in a where clause") {
        helpers::expect_diagnostics(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const Plain = struct { x: i32 };
const Sendable = struct { x: i32 };
impl Send for Sendable {}
const pinned = fn(comptime T: type): i32 where T: !Send { return 7; };
pub const main = fn(): i32 { return pinned(Plain) + pinned(Sendable); };
)",
                                    sema::diagnostic{error::UNMET_BOUND, std::pair{6UZ, 42UZ}},
                                    sema::diagnostic{error::UNMET_BOUND, std::pair{6UZ, 58UZ}});
    }

    SECTION("in an `impl` bound") {
        rejects(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const Show = interface { pub const show = fn(&self): i32; };
const Plain = struct { x: i32 };
impl Show for Plain { pub const show = fn(&self): i32 { return self.x; }; }
const park = fn(x: &impl (Show + !Send)): i32 { return x.show(); };
pub const main = fn(): i32 {
    let p = Plain{ .x = 2 };
    return park(&p);
};
)",
                error::UNSATISFIED_BOUND,
                8,
                16);
    }
}

TEST_CASE("An interface can require that its implementers never implement another") {
    helpers::expect_accepted(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const Rooted = interface : !Send { pub const root = fn(&self): i32; };
const Handle = struct { x: i32 };
impl !Send for Handle {}
impl Rooted for Handle { pub const root = fn(&self): i32 { return self.x; }; }
comptime { @assert(@implements(Handle, Rooted)); }
pub const main = fn(): i32 { return (Handle{ .x = 0 }).root(); };
)");

    rejects(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const Rooted = interface : !Send { pub const root = fn(&self): i32; };
const Plain = struct { x: i32 };
impl Rooted for Plain { pub const root = fn(&self): i32 { return self.x; }; }
pub const main = fn(): i32 { return 0; };
)",
            error::MISSING_REQUIRED_IMPL,
            4,
            0);
}

TEST_CASE("A body bounded by `!I` knows its type never implements `I`") {
    SECTION("it can't use the type as `I`") {
        rejects(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const pinned = fn(comptime T: type, x: &T): i32 where T: !Send { return x.send(); };
pub const main = fn(): i32 { return 0; };
)",
                error::BODY_EXCEEDS_BOUNDS,
                2,
                78);
    }

    SECTION("it can pass the type where `!I` is asked, and not where `I` is") {
        helpers::expect_accepted(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const inner = fn(comptime T: type): i32 where T: !Send { return 1; };
const outer = fn(comptime T: type): i32 where T: !Send { return inner(T); };
pub const main = fn(): i32 { return 0; };
)");
        rejects(R"(
const Send = interface { pub const send = fn(&self): i32 { return 1; }; };
const needs = fn(x: &impl Send): i32 { return x.send(); };
const outer = fn(comptime T: type, x: &T): i32 where T: !Send { return needs(x); };
pub const main = fn(): i32 { return 0; };
)",
                error::BODY_EXCEEDS_BOUNDS,
                3,
                76);
    }
}

TEST_CASE("`!` in a bound names an interface") {
    rejects(R"(
const Foo = struct { x: i32 };
const f = fn(comptime T: type): i32 where T: !Foo { return 1; };
pub const main = fn(): i32 { return f(u8); };
)",
            error::TYPE_MISMATCH,
            2,
            45);
}

} // namespace ghoti::tests
