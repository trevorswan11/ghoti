#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A module-scope @cfg picks exactly one declaration") {
    CHECK(helpers::compile_and_run(R"(
        @cfg(ptr_bits >= 16) { let N = 42; }
        else                 { let N = 7; }

        pub const main = fn(): i32 { return N; };
    )") == 42);
}

TEST_CASE("An else-@cfg chain falls through to the final else") {
    CHECK(helpers::compile_and_run(R"(
        @cfg(ptr_bits == 7)      { let N = 1; }
        else @cfg(ptr_bits == 9) { let N = 2; }
        else                     { let N = 9; }

        pub const main = fn(): i32 { return N; };
    )") == 9);
}

TEST_CASE("A @cfg statement gates control flow inside a function body") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            @cfg(ptr_bits == 64) { return 64; }
            else                 { return 32; }
        };
    )") == 64);
}

TEST_CASE("A @cfgValue predicate constant is readable as a comptime bool") {
    CHECK(helpers::compile_and_run(R"(
        const IS_WIDE = @cfgValue(ptr_bits >= 32);

        pub const main = fn(): i32 {
            if comptime (IS_WIDE) { return 1; }
            else                   { return 0; }
        };
    )") == 1);
}

TEST_CASE("@cfgValue constants may chain acyclically and gate a @cfg block") {
    CHECK(helpers::compile_and_run(R"(
        const A = @cfgValue(ptr_bits >= 8);
        const B = @cfgValue(A);
        const C = @cfgValue(A and B);

        @cfg(C) { let R = 5; } else { let R = 0; }

        pub const main = fn(): i32 { return R; };
    )") == 5);
}

TEST_CASE("The @cfgValue guard form yields a per-target comptime value") {
    CHECK(helpers::compile_and_run(R"(
        const WORD = @cfgValue(
            ptr_bits == 64 => 8,
            ptr_bits == 32 => 4,
            _              => 2,
        );

        pub const main = fn(): i32 { return WORD * 5; };
    )") == 40);
}

TEST_CASE("A @cfgValue guard arm with several predicates is taken when any of them holds") {
    CHECK(helpers::compile_and_run(R"(
        const A = @cfgValue(
            ptr_bits == 7,
            ptr_bits == 64,
            ptr_bits == 9, => 3,
            _ => 1,
        );
        const B = @cfgValue(ptr_bits == 7, ptr_bits == 9 => 10, _ => 20);

        pub const main = fn(): i32 { return A + B; };
    )") == 23);
}

TEST_CASE("A @cfgValue guard arm may yield a nested @cfgValue") {
    CHECK(helpers::compile_and_run(R"(
        const N = @cfgValue(
            ptr_bits == 64 => @cfgValue(ptr_bits == 3 => 100, _ => 200),
            _ => 0,
        );

        pub const main = fn(): i32 { return N; };
    )") == 200);
}

namespace {

constexpr std::string_view GOOD_BACKEND{R"(
    pub const value = fn(): i32 { return 77; };
)"};

constexpr std::string_view BROKEN_BACKEND{R"(
    this is not valid ghoti @@@ !!!
)"};

} // namespace

TEST_CASE("A non-selected @cfg import is never parsed") {
    const auto exit_code{helpers::compile_and_run(
        R"(
            @cfg(ptr_bits == 64) import "good.gh"   as backend;
            else                 import "broken.gh" as backend;

            pub const main = fn(): i32 { return backend.value(); };
        )",
        {
            helpers::mock_file{"good.gh", GOOD_BACKEND, "good"},
            helpers::mock_file{"broken.gh", BROKEN_BACKEND, "broken"},
        })};

    CHECK(exit_code == 77);
}

TEST_CASE("A selected struct @cfg block contributes real, ordered fields") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            a: i32,
            @cfg(ptr_bits >= 16) { b: i32, c: i32 }
            d: i32,
        };

        pub const main = fn(): i32 {
            let s = S{ .a = 1, .b = 2, .c = 3, .d = 4 };
            return s.a + s.b + s.c + s.d;
        };
    )") == 10);
}

TEST_CASE("@cfg selects an aggregate member and its methods stay callable") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            n: i32,
            @cfg(ptr_bits == 64) { const scale = fn(v: i32): i32 { return v * 2; }; }
            else                 { const scale = fn(v: i32): i32 { return v * 3; }; }
        };

        pub const main = fn(): i32 { return S.scale(21); };
    )") == 42);
}

TEST_CASE("An unselected struct @cfg block drops its fields; else wins") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            a: i32,
            @cfg(ptr_bits == 7) { unused: i32 }
            else                { fallback: i32 }
        };

        pub const main = fn(): i32 {
            let s = S{ .a = 40, .fallback = 2 };
            return s.a + s.fallback;
        };
    )") == 42);
}

TEST_CASE("A non-generic `if comptime` over a @cfgValue prunes the dead arm") {
    CHECK(helpers::compile_and_run(R"(
        const IS_64 = @cfgValue(ptr_bits == 64);

        pub const main = fn(): i32 {
            if comptime (IS_64) { return 123; }
            else                 { return never_declared_symbol + also_never; }
        };
    )") == 123);
}

TEST_CASE("A generic `if comptime` prunes the dead arm per instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(comptime T: type, x: T): i32 {
            if comptime (T == i32) { return 100; }
            else                    { return x.no_such_method_on_this_type(); }
        };

        pub const main = fn(): i32 { return pick(i32, 5); };
    )") == 100);
}

TEST_CASE("A valued `if comptime` over a @cfgValue takes the live arm's type") {
    CHECK(helpers::compile_and_run(R"(
        const IS_64 = @cfgValue(ptr_bits == 64);

        pub const main = fn(): i32 {
            let n = if comptime (IS_64) 7 else true;
            return n + 35;
        };
    )") == 42);
}

TEST_CASE("A non-taken @cfgValue guard arm with @compileError is inert") {
    CHECK(helpers::compile_and_run(R"(
        const SYS = @cfgValue(
            ptr_bits == 64 => 30,
            _              => @compileError("unsupported pointer width"),
        );

        pub const main = fn(): i32 { return SYS + 12; };
    )") == 42);
}

TEST_CASE("A @cfg-gated enum variant is real and usable") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = enum {
            A,
            @cfg(ptr_bits >= 16) { B, C = 42 }
            D,
        };

        pub const main = fn(): i32 {
            const t = Tag.C;
            return match (t) {
                .A => 0,
                .B => 1,
                .C |c| => @backingInt(c),
                .D => 3,
            };
        };
    )") == 42);
}

TEST_CASE("A non-braced @cfg arm on a variant / field may be followed by a bare else") {
    CHECK(helpers::compile_and_run(R"(
        const Tag = enum : u32 {
            A = 1u32,
            @cfg(ptr_bits >= 16) TAKEN = 64u32,
            else DEAD = 32u32,
            _,
        };
        pub const main = fn(): i32 { return @intCast(i32, @backingInt(Tag.TAKEN)); };
    )") == 64);

    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            a: i32,
            @cfg(ptr_bits >= 16) w: i32,
            else dead: i64,
            b: i32,
        };
        pub const main = fn(): i32 {
            let s: S = .{ .a = 1, .w = 5, .b = 1 };
            return s.w + s.a + s.b;
        };
    )") == 7);
}

TEST_CASE("A `@cfg`-gated member may follow a non-exhaustive enum's `_` marker") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum : u32 {
            A = 1u32,
            _,
            @cfg(ptr_bits >= 16) pub const label = fn(): i32 { return 7; };
            else pub const label = fn(): i32 { return 3; };
        };
        pub const main = fn(): i32 { return E.label(); };
    )") == 7);
}

TEST_CASE("A re-exported @cfgValue constant is usable cross-module as a value") {
    const auto exit_code{helpers::compile_and_run(
        R"(
            import "sys.gh" as sys;
            pub const main = fn(): i32 {
                let mut buf: [sys.word]i32 = undefined;
                buf[sys.word - 1uz] = 3;
                let via_if = if comptime (sys.is_wide) 4 else 2;
                let via_val = sys.is_wide;
                return buf[sys.word - 1uz] + via_if + (if (via_val) 1 else 0);
            };
        )",
        {helpers::mock_file{"sys.gh",
                            R"(
            pub const is_wide = @cfgValue(ptr_bits >= 32);
            pub const word = @cfgValue(
                ptr_bits == 64 => 8uz,
                ptr_bits == 32 => 4uz,
                _              => @compileError("unsupported"),
            );
        )",
                            "sys"}})};
    CHECK(exit_code == 8);
}

TEST_CASE("A predicate reads another module's @cfgValue through its public imports") {
    const auto exit_code{helpers::compile_and_run(
        R"(
            import "sys.gh" as sys;
            @cfg(sys.backend.IS_WIDE and !sys.NARROW) { const pick = fn(): i32 { return 8; }; }
            else                                      { const pick = fn(): i32 { return 1; }; }

            pub const main = fn(): i32 {
                @cfg(sys.NARROW) { return 2; }
                return pick();
            };
        )",
        {
            helpers::mock_file{"sys.gh", R"(
                @cfg(ptr_bits >= 16) { pub import "wide.gh" as backend; }
                else                 { pub import "missing.gh" as backend; }
                pub const NARROW = @cfgValue(!backend.IS_WIDE);
            )"},
            helpers::mock_file{"wide.gh", "pub const IS_WIDE = @cfgValue(ptr_bits >= 16);"},
        })};
    CHECK(exit_code == 8);
}

TEST_CASE("Endian is decided at compile time and exactly one arm runs") {
    CHECK(helpers::compile_and_run(R"(
        @cfg(endian == .little) { let MARK = 1; }
        else                    { let MARK = 2; }

        pub const main = fn(): i32 {
            @cfg(endian == .big) { return 20; }
            else                 { return MARK + 40; }
        };
    )") == 41);
}

TEST_CASE("`testing` is true only in a test build") {
    CHECK(helpers::compile_and_run_tests(R"(
        const IN_TESTS = @cfgValue(testing);
        @cfg(testing) {
            const only_in_tests = fn(): i32 { return 40; };
        }
        test "sees testing" {
            @expect(IN_TESTS);
            @expect(only_in_tests() == 40);
        }
    )") == 0);

    constexpr auto program{R"(
        const IN_TESTS = @cfgValue(testing);
        @cfg(testing) {
            const only_in_tests = fn(): i32 { return 40; };
        }
        pub const main = fn(): i32 { if (IN_TESTS) { return 1; } return 2; };
        test "uses a test-only helper" { @expect(only_in_tests() == 40); }
        test "broken" { let x: i32 = true; }
    )"};
    helpers::expect_accepted(program, {}, stdx::none, false);
    helpers::expect_compile_error(program);
}

TEST_CASE("@[cfg] on declarations picks the one a build keeps") {
    CHECK(helpers::compile_and_run(R"(
        @[cfg(ptr_bits >= 16)] const width = fn(): i32 { return 40; };
        @[cfg(ptr_bits < 16)] const width = fn(): i32 { return never_declared(); };

        const Extra = struct {
            @[cfg(ptr_bits >= 16)] pub const more = 2;
            @[cfg(ptr_bits < 16)] pub const more = also_never_declared;
        };

        pub const main = fn(): i32 {
            @[cfg(ptr_bits < 16)] let unused = not_declared_either;
            return width() + Extra.more;
        };
    )") == 42);
}

} // namespace ghoti::tests
