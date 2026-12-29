#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("A constant's type may hold a slice of itself (#1216)") {
    CHECK(helpers::compile_and_run(R"(
        const Node = struct<'r> { v: i32, kids: []'r Node };
        const leaves: [2]Node = .{ .{ .v = 2, .kids = &.{} }, .{ .v = 3, .kids = &.{} } };
        const root: Node = .{ .v = 1, .kids = leaves[..] };

        const Cond = union<'r>(enum) { always: void, level: i32, all: []'r Cond };
        const both: Cond = .{ .all = &.{ .always, .{ .level = 4 } } };

        const total = fn(n: ^Node): i32 {
            let mut sum = n.v;
            for (n.kids) |kid| { sum += total(^kid); }
            return sum;
        };

        pub const main = fn(): i32 {
            if (total(^root) != 6) { return 1; }
            match (both) {
                .all(|items|) => { if (items.len != 2) { return 2; } },
                _ => { return 3; },
            }
            return 0;
        };
    )") == 0);
}

} // namespace ghoti::tests
