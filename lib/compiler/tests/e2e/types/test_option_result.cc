#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("builtin's Option and Result work without std") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut o: builtin.Option(i32) = .empty;
            let slot = o.get_or_insert(40);
            *slot += 1;
            if (o.as_mut()) |v| { *v += 1; }

            let r: builtin.Result(i32, bool) = .of(o.unwrap());
            return r.expect("is ok");
        };
    )") == 42);
}

TEST_CASE("take and replace leave the option they say", "[option]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut o: builtin.Option(i32) = .of(7);
            let old = o.replace(30);
            let taken = o.take();
            if (o.is_some()) return 1;
            return old.unwrap() + taken.unwrap() + 5;
        };
    )") == 42);
}

TEST_CASE("unwrap and expect panic on the empty case", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let o: builtin.Option(i32) = .empty;
            return o.unwrap();
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r: builtin.Result(i32, bool) = .fail(true);
            return r.expect("needs a value");
        };
    )") != 0);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let r: builtin.Result(i32, i32) = .of(1);
            return r.unwrap_err();
        };
    )") != 0);
}

} // namespace ghoti::tests
