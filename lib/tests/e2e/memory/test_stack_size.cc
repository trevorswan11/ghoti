#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/codegen.hh"

namespace ghoti::tests {

// Windows gives a main thread 1 MiB unless the image asks for more, which this overflows
TEST_CASE("a local larger than a megabyte fits the default stack") {
    CHECK(helpers::compile_and_run(R"(
        const touch = fn(buf: ^mut [4194304]u8, at: usize): u8 {
            (*buf)[at] = @intCast(u8, at % 251);
            return (*buf)[at];
        };

        pub const main = fn(): i32 {
            let mut buf: [4194304]u8 = undefined;
            return @intCast(i32, touch(^mut buf, 4194303)) + @intCast(i32, touch(^mut buf, 7));
        };
    )") == (4'194'303 % 251) + 7);
}

TEST_CASE("an executable that sizes its stack runs with it") {
    auto linker_opts{helpers::default_linker_options()};
    linker_opts.stack_size = u64{65'536};
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut buf: [1024]u8 = undefined;
            buf[1023] = 9;
            return @intCast(i32, buf[1023]);
        };
    )",
                                   {},
                                   linker_opts) == 9);
}

} // namespace ghoti::tests
