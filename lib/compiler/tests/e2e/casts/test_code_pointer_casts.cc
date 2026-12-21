#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("An `extern fn` is a code pointer the pointer casts take and give") {
    CHECK(helpers::compile_and_run(R"(
        const F = extern fn(x: i32) callconv(.c): i32;
        const bump = fn(x: i32) callconv(.c): i32 { return x + 1; };

        pub const main = fn(): i32 {
            let f: F = bump;
            let address = @intFromPtr(f);
            let again = @ptrFromInt(F, address);
            let opaque_ptr = @ptrCast(^opaque, again);
            let back = @ptrCast(F, opaque_ptr);
            return back(again(40));
        };
    )") == 42);
}

TEST_CASE("An erased `fn` value isn't a code pointer to cast") {
    CHECK(helpers::raised(R"(
        const f = fn(g: fn(x: i32): i32): usize { return @intFromPtr(g); };
    )",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
