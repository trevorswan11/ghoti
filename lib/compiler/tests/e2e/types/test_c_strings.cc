#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A string literal is the C string a '^c_char' or '^u8' points at (#1166)") {
    CHECK(helpers::compile_and_run(R"(
        const len = fn(s: ^c_char): i32 {
            let bytes = @ptrCast(^u8, s);
            let mut n: usize = 0;
            while (n < 60 and bytes[n] != 0) : (n += 1) {}
            return @intCast(n);
        };
        const four: ^c_char = "four";
        let sevens: ^u8 = "sevens!";
        const Named = extern struct { name: ^c_char };

        pub const main = fn(): i32 {
            let hello: ^c_char = "hello";
            let empty: ^c_char = "";
            let named: Named = .{ .name = "ab" };
            if (len(hello) != 5) { return 1; }
            if (len("six666") != 6) { return 2; }
            if (len(four) != 4) { return 3; }
            if (len(@ptrCast(^c_char, sevens)) != 7) { return 4; }
            if (len(empty) != 0) { return 5; }
            if (len(named.name) != 2) { return 6; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A sentinel string's '.ptr' reaches its terminator") {
    // Two literals laid side by side once ran together when read as C strings
    CHECK(helpers::compile_and_run(R"(
        const len = fn(s: ^u8): i32 {
            let mut n: usize = 0;
            while (n < 60 and s[n] != 0) : (n += 1) {}
            return @intCast(n);
        };
        const tail = "hiX";
        pub const main = fn(): i32 {
            comptime { @assert("hi".ptr[2] == 0); }
            let first: ^u8 = "hello".ptr;
            let second: ^u8 = tail.ptr;
            return len(first) * 10 + len(second);
        };
    )") == 53);
}

TEST_CASE("Only a known sentinel string becomes a C pointer, and only a read-only one") {
    const auto source{GENERATE("const p: ^mut c_char = \"hi\";",
                               "const p: ^i8 = \"hi\";",
                               "const p: ^u16 = \"hi\";",
                               "const a: [2]u8 = .{ 1, 2 }; const p: ^u8 = a;")};
    CAPTURE(source);
    CHECK(helpers::raised(source, sema::error::TYPE_MISMATCH));

    // A string only the running program knows converts where it's written
    CHECK(helpers::raised("pub const f = fn(s: [:0]u8): ^c_char { return s; };",
                          sema::error::RETURN_TYPE_MISMATCH));
}

} // namespace ghoti::tests
