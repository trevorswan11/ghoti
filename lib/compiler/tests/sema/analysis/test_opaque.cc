#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "compiler/syntax/error.hh"
#include "helpers/ast.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Each 'opaque { ... }' declares a type of its own") {
    helpers::expect_accepted(R"(
        const File = opaque {};
        const Sock = opaque {};
        comptime {
            @assert(File != Sock);
            @assert(File != opaque);
            @assert(File == File);
        }
    )");
}

TEST_CASE("A pointer to a declared opaque converts only to itself and to '^opaque'") {
    const std::string_view prelude{R"(
        const File = opaque {};
        const Sock = opaque {};
        extern const open: extern fn(): ^mut File;
        extern const raw: extern fn(): ^mut opaque;
    )"};

    SECTION("To '^opaque', and back with a cast") {
        helpers::expect_accepted(fmt::format(R"({}
            pub const f = fn(): ^mut File {{
                let erased: ^mut opaque = open();
                let same: ^File = open();
                _ = same;
                return @ptrCast(^mut File, erased);
            }};
        )",
                                             prelude));
    }

    SECTION("Not to another opaque, nor from '^opaque', nor from any other pointer") {
        const auto body{GENERATE("let s: ^mut Sock = open(); _ = s;",
                                 "let x: ^mut File = raw(); _ = x;",
                                 "let mut n: i32 = 0; let x: ^mut File = ^mut n; _ = x;")};
        CAPTURE(body);
        CHECK(helpers::raised(fmt::format("{} pub const f = fn(): void {{ {} }};", prelude, body),
                              sema::error::TYPE_MISMATCH));
    }
}

TEST_CASE("A declared opaque has members and implements interfaces") {
    helpers::expect_accepted(R"(
        const Closer = interface { pub const shut = fn(&mut self): i32; };
        const File = opaque {
            pub const limit = 8;
            pub const close = fn(&mut self): i32 { return limit; };
        };
        impl Closer for File { pub const shut = fn(&mut self): i32 { return self.close(); }; }
        const shut_any = fn(c: &mut impl Closer): i32 { return c.shut(); };
        pub const f = fn(file: ^mut File): i32 {
            comptime { @assert(File.limit == 8); }
            let erased: ^mut dyn Closer = file;
            return file.close() + shut_any(&mut *file) + erased.shut();
        };
    )");
}

TEST_CASE("An opaque a type constructor returns is one type per argument") {
    helpers::expect_accepted(R"(
        const Handle = fn(comptime T: type): type {
            return opaque { pub const Elem = T; };
        };
        comptime {
            @assert(Handle(u8) == Handle(u8));
            @assert(Handle(u8) != Handle(u16));
            @assert(Handle(u16).Elem == u16);
        }
    )");
}

TEST_CASE("A declared opaque has no size either") {
    const auto use{
        GENERATE("const S = struct { f: File }; pub const g = fn(s: ^S): void { _ = s; };",
                 "pub const g = fn(f: File): void { _ = f; };",
                 "pub const g = fn(f: ^File): void { let v = *f; _ = v; };",
                 "pub const n = @sizeOf(File);")};
    CAPTURE(use);
    CHECK(helpers::raised(fmt::format("const File = opaque {{}}; {}", use),
                          sema::error::ILLEGAL_OPAQUE_TYPE));
}

TEST_CASE("A function type is written inside a field's type, as a nullable callback is") {
    helpers::expect_accepted(R"(
        const Node = extern struct {
            next: ^mut Node,
            visit: builtin.Option(extern fn(node: ^Node, depth: c_int): void),
            free: extern fn(node: ^mut Node): void,
        };
        const Table = extern union { each: builtin.Option(extern fn(): c_int), raw: usize };
        comptime {
            @assert(@sizeOf(Node) == 3 * @sizeOf(usize));
            @assert(@sizeOf(Table) == @sizeOf(usize));
        }
    )");
}

TEST_CASE("A C header import is an error where nothing in the build reads C") {
    CHECK(helpers::raised("import c \"sqlite3.h\" as sqlite;\npub const main = fn(): void {};",
                          sema::error::C_HEADER_IMPORT_UNAVAILABLE));
    // Inside a function and inside a type too
    CHECK(helpers::raised("pub const f = fn(): void { import c \"a.h\" as a; };",
                          sema::error::C_HEADER_IMPORT_UNAVAILABLE));
    CHECK(helpers::raised("const S = struct { import c \"a.h\" as a; };\nconst v: S = .{};",
                          sema::error::C_HEADER_IMPORT_UNAVAILABLE));
    // It needs a name like any file import
    helpers::test_parser_fail(
        "import c \"sqlite3.h\";",
        syntax::diagnostic{"All file imports must be aliased to an identifier",
                           syntax::error::FILE_IMPORT_MISSING_ALIAS,
                           0,
                           0});
}

TEST_CASE("An opaque's body holds no fields") {
    helpers::test_parser_fail(
        "const File = opaque { fd: i32 };",
        syntax::diagnostic{"An opaque type has no fields; its body holds only declarations",
                           syntax::error::ILLEGAL_OPAQUE_BODY,
                           0,
                           22});
}

TEST_CASE("A '{' after a signature's 'opaque' still opens the body") {
    helpers::expect_accepted(R"(
        pub const f = fn(p: ^mut opaque): ^mut opaque { return p; };
        pub const g = fn(p: ^opaque): ^opaque { return p; };
    )");
}

} // namespace ghoti::tests
