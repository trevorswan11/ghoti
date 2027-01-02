#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(const Drop = builtin.Drop;
const File = struct { fd: i32 };
impl Drop for File { pub const drop = fn(&mut self): void { self.fd = -1; }; }
const Two = struct { a: File, b: File };
const open = fn(fd: i32): File { return .{ .fd = fd }; };
const take = fn(f: File): i32 { return f.fd; };
)"};

// The prelude's lines come first, so a body's first line is line 6
constexpr usize BODY{6};

auto accepts(std::string_view body) -> void {
    helpers::expect_accepted(fmt::format("{}{}", PRELUDE, body));
}

// What analysis reports
[[nodiscard]] auto regions_of(std::string_view body) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}", PRELUDE, body));
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {});
}

auto rejects(std::string_view body, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(fmt::format("{}{}", PRELUDE, body),
                                sema::diagnostic{code, std::pair{BODY + line, column}});
}

} // namespace

TEST_CASE("A large table takes no longer beside a type with something to drop") {
    std::string table{"pub const table = [_][4]u64{\n"};
    for (usize row{0}; row < 25'000; ++row) { table += "    [_]u64{1, 2, 3, 4},\n"; }
    table += "};\n";

    const auto time{[&](std::string_view before) {
        const auto start{std::chrono::steady_clock::now()};
        helpers::expect_accepted(fmt::format("{}{}", before, table));
        return std::chrono::steady_clock::now() - start;
    }};
    const auto alone{time("")};
    CHECK(time(PRELUDE) < alone * 4);
}

TEST_CASE("A type with something to drop is move-only") {
    rejects("pub const run = fn(): i32 {\n    let a = open(1);\n    let b = a;\n"
            "    return take(move b);\n};\n",
            error::MOVE_ONLY_COPY,
            2,
            4);
    rejects("pub const run = fn(t: Two): i32 { let n = take(t.a); return n; };\n",
            error::MOVE_ONLY_COPY,
            0,
            48);
    accepts("comptime {\n"
            "    if (@implements(File, builtin.Copy)) @compileError(\"copied\");\n"
            "    if (@implements(Two, builtin.Copy)) @compileError(\"copied\");\n"
            "    if (!@implements(Two, builtin.NeedsDrop)) @compileError(\"kept\");\n"
            "    if (!@implements([2]File, builtin.NeedsDrop)) @compileError(\"kept\");\n"
            "    if (@implements(&File, builtin.NeedsDrop)) @compileError(\"borrowed\");\n"
            "    if (@implements(^File, builtin.NeedsDrop)) @compileError(\"pointed at\");\n"
            "    if (@implements(u32, builtin.NeedsDrop)) @compileError(\"plain\");\n"
            "}\n");
}

TEST_CASE("Only a struct, a union or an enum implements `Drop`, for every instance of it") {
    constexpr auto ILLEGAL{error::ILLEGAL_DROP_IMPL};
    constexpr auto DROP{"{ pub const drop = fn(&mut self): void { _ = self; }; }"};
    rejects("impl !Drop for Two {}\n", ILLEGAL, 0, 0);
    rejects("impl builtin.NeedsDrop for Two {}\n", ILLEGAL, 0, 0);
    rejects(
        fmt::format("const Box = fn(comptime T: type): type {{ return struct {{ v: T }}; }};\n"
                    "impl(T: type) Drop for Box(T) where T: builtin.Copy {}\n"
                    "pub const run = fn(): void {{ let _b: Box(File) = .{{ .v = open(1) }}; }};\n",
                    DROP),
        ILLEGAL,
        1,
        0);
    accepts(fmt::format("const Fd = enum : i32 {{ none = -1, _ }};\nimpl Drop for Fd {}\n", DROP));
    accepts(fmt::format("const D = Drop;\nconst Own = struct {{ n: u8 }};\nimpl D for Own {}\n"
                        "comptime {{ if (@implements(Own, builtin.Copy)) @compileError(\"\"); }}\n",
                        DROP));
}

TEST_CASE("A field nothing would drop can't need dropping") {
    constexpr auto FIELD{error::UNDROPPABLE_FIELD};
    rejects("const E = extern struct { f: File };\nconst n = @sizeOf(E);\n", FIELD, 0, 17);
    rejects("const U = union(void) { f: File, n: u8 };\nconst n = @sizeOf(U);\n", FIELD, 0, 10);
    accepts("const E = extern struct { f: ^File };\nconst n = @sizeOf(E);\n");
}

TEST_CASE("A field is moved out of a type that only holds what it drops") {
    accepts("pub const run = fn(t: Two): i32 { return take(move t.a); };\n");
    accepts("pub const run = fn(t: Two): File { return t.b; };\n");
    constexpr std::string_view OWN{
        "const Own = struct { f: File };\n"
        "impl Drop for Own { pub const drop = fn(&mut self): void { _ = self; }; }\n"};
    rejects(fmt::format("{}pub const run = fn(o: Own): File {{ return move o.f; }};\n", OWN),
            error::ILLEGAL_MOVE,
            2,
            42);
    rejects(fmt::format("{}pub const run = fn(o: Own): File {{ return o.f; }};\n", OWN),
            error::ILLEGAL_MOVE,
            2,
            43);
}

TEST_CASE("A `defer` that only drops what its scope drops anyway warns, with a fix") {
    const auto                 warned{[](std::string_view body) {
        mod::memory_loader loader;
        loader.add(helpers::TEST_FILENAME, fmt::format("{}{}", PRELUDE, body));
        return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {});
    }};
    constexpr std::string_view body{"pub const run = fn(): i32 {\n    let a = open(1);\n"
                                    "    defer builtin.drop(move a);\n    return a.fd;\n};\n"};
    const auto                 found{warned(body)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& warning{*found.warnings.begin()};
    CHECK(warning.get_error() == error::REDUNDANT_DROP);
    REQUIRE(warning.get_fixes().size() == 1);
    CHECK(helpers::edited(fmt::format("{}{}", PRELUDE, body), warning.get_fixes()[0].edits) ==
          fmt::format("{}pub const run = fn(): i32 {{\n    let a = open(1);\n    \n"
                      "    return a.fd;\n}};\n",
                      PRELUDE));

    // Sooner than its own scope would, or not only a drop
    CHECK(warned("pub const run = fn(): void {\n    let a = open(1);\n    {\n"
                 "        defer builtin.drop(move a);\n    }\n};\n")
              .warnings.empty());
    CHECK(warned("pub const run = fn(n: &mut i32): void {\n    let a = open(1);\n"
                 "    defer {\n        n += 1;\n        builtin.drop(move a);\n    }\n};\n")
              .warnings.empty());
}

TEST_CASE("Unwrapping a type that holds more than it gives is refused where that would be lost") {
    constexpr std::string_view holder{
        "const Holder = struct { v: File, more: File, ok: bool };\n"
        "impl builtin.Unwrappable for Holder {\n    const Output = File;\n    const Residual = "
        "u32;\n"
        "    pub const branch = fn(&mut? self): builtin.Flow(&mut? File, u32) {\n"
        "        return if (self.ok) .{ .@\"continue\" = &mut? self.v } else .{ .@\"break\" = 7 "
        "};\n"
        "    };\n}\n"
        "const make = fn(): Holder { return .{ .v = open(1), .more = open(2), .ok = true }; };\n"};
    const auto refused{[&](std::string_view body, usize column) {
        rejects(fmt::format("{}pub const run = fn(): i32 {{ {} return 0; }};\n", holder, body),
                error::ILLEGAL_MOVE,
                9,
                column);
    }};
    refused("if (make()) |f| { return f.fd; }", 36);
    refused("while (make()) |f| { return f.fd; }", 39);
    refused("let f = make()!; return f.fd;", 40);
    accepts(fmt::format("{}pub const run = fn(): i32 {{ if (make()) |&f| {{ return f.fd; }} "
                        "return 0; }};\n",
                        holder));
}

TEST_CASE("A capture that would copy offers to borrow instead") {
    const std::string_view source{GENERATE("pub const run = fn(o: &builtin.Option(File)): i32 { if "
                                           "(*o) |v| { return v.fd; } return 0; };\n",
                                           "pub const run = fn(t: &Two): i32 { return match (*t) { "
                                           ".{ .a = |v|, .b = |_| } => v.fd }; };\n")};
    mod::memory_loader     loader;
    const auto             whole{fmt::format("{}{}", PRELUDE, source)};
    loader.add(helpers::TEST_FILENAME, whole);
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    const auto& copied{*found.errors.begin()};
    CHECK(copied.get_error() == error::MOVE_ONLY_COPY);
    REQUIRE(copied.get_fixes().size() == 1);
    const auto fixed{helpers::edited(whole, copied.get_fixes()[0].edits)};
    CHECK(fixed.contains("|&v|"));
    helpers::expect_accepted(fixed);
}

TEST_CASE("Only the compiler calls `drop`") {
    constexpr auto DIRECT{error::DIRECT_DROP_CALL};
    rejects("pub const run = fn(): void { let mut a = open(1); a.drop(); };\n", DIRECT, 0, 56);
    rejects(
        "pub const run = fn(): void { let mut a = open(1); Drop.drop(&mut a); };\n", DIRECT, 0, 59);
    accepts("pub const run = fn(): void { let a = open(1); builtin.drop(move a); };\n");
}

TEST_CASE("What is lent of a value ends as the value is dropped") {
    const auto warned{[](std::string_view body) {
        const auto source{fmt::format(
            "const Guard = struct<'r> {{ f: &'r File, n: u8 }};\n"
            "impl Drop for Guard {{ pub const drop = fn(&mut self): void {{ _ = self.f; }}; }}\n"
            "const View = struct<'r> {{ f: &'r File, n: u8 }};\n{}",
            body)};
        INFO(source);
        const auto found{regions_of(source)};
        usize      outlived{0};
        for (const auto& reported : found.errors) {
            outlived += reported.get_error() == error::BORROW_OUTLIVED ? 1U : 0U;
        }
        return outlived;
    }};
    // A guard's own drop still reads what it borrows, which a later local takes with it
    CHECK(warned("pub const run = fn(): void {\n    let first = open(1);\n"
                 "    let mut g: Guard = .{ .f = &first, .n = 0 };\n    let last = open(2);\n"
                 "    g = .{ .f = &last, .n = g.n };\n};\n") == 1);
    CHECK(warned("pub const run = fn(): void {\n    let first = open(1);\n"
                 "    let mut g: View = .{ .f = &first, .n = 0 };\n    let last = open(2);\n"
                 "    g = .{ .f = &last, .n = g.n };\n};\n") == 0);
    CHECK(warned("pub const run = fn(): i32 {\n    let a = open(1);\n    let b = &a;\n"
                 "    builtin.drop(move a);\n    return b.fd;\n};\n") == 1);
}

TEST_CASE("A value returned through a reference is read before anything is dropped") {
    constexpr std::string_view LENT{
        "const Guard = struct<'r> { f: &'r File, n: u8, name: []'static u8,\n"
        "    pub const get = fn(&self): &u8 { return &self.n; };\n"
        "    pub const title = fn(&self): &[]'static u8 { return &self.name; }; };\n"
        "impl Drop for Guard { pub const drop = fn(&mut self): void { self.n = 0; }; }\n"
        "const Plain = struct { n: u8, pub const get = fn(&self): &u8 { return &self.n; }; };\n"
        "const Pair = struct { a: u8, b: u8 };\n"
        "const lend = fn(f: &File): Guard { return .{ .f = f, .n = 4, .name = \"g\" }; };\n"};
    const auto reads{[&](std::string_view result, std::string_view body) {
        accepts(fmt::format("{}pub const run = fn(f: &File, on: bool): {} {{ _ = on; {} }};\n",
                            LENT,
                            result,
                            body));
    }};
    reads("u8", "let g = lend(f); return g.get();");
    reads("u8", "return lend(f).get();");
    reads("u8", "let g = lend(f); if (on) return g.get(); return 1;");
    reads("u8", "let g = lend(f); let r = g.get(); if (on) return r; return r + 1;");
    reads("u8", "let g = lend(f); defer _ = g.n; return g.get();");
    reads("u8", "let p: Plain = .{ .n = 1 }; return p.get();");
    reads("builtin.Option(u8)", "let g = lend(f); return .some(g.get());");
    reads("builtin.Option(u8)", "let g = lend(f); return g.get();");
    reads("builtin.Result(u8, u8)",
          "let g = lend(f); if (on) return .err(g.get()); "
          "return .ok(g.get());");
    reads("Pair", "let g = lend(f); return .{ .a = g.get(), .b = 1 };");
    reads("[]u8", "let g = lend(f); return g.title();");
    reads("[]u8", "let g = lend(f); let t: []'static u8 = g.title(); return t;");

    // A read-only slice doesn't become one to write through on the way out
    constexpr std::string_view POLY{"pub const run = fn<'a>(x: []'a mut? u8, r: &'a []'a {}u8): "
                                    "[]'a mut? u8 {{ _ = x; {}return r; }};\n"
                                    "pub const use = fn(a: []mut u8, b: []{}u8): void {{ "
                                    "let m = run(a, &b); m[0] = 1; }};\n"};
    for (const std::string_view held : {"", "let _f = open(1); "}) {
        const auto found{regions_of(fmt::format(POLY, "", held, ""))};
        CAPTURE(held);
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors.begin()->get_error() == error::RETURN_TYPE_MISMATCH);
        accepts(fmt::format("pub const run = fn<'a>(x: &'a []'a mut? u8): []'a mut? u8 {{ {}return "
                            "x; }};\n",
                            held));
    }

    // A result that borrows still can't outlive what it borrows
    const auto outlives{[&](std::string_view result, std::string_view body) {
        const auto found{regions_of(
            fmt::format("{}pub const run = fn(f: &File): {} {{ {} }};\n", LENT, result, body))};
        CAPTURE(result, body);
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors.begin()->get_error() == error::BORROW_OUTLIVED);
    }};
    outlives("&u8", "let g = lend(f); return g.get();");
    outlives("&u8", "let p: Plain = .{ .n = 1 }; return p.get();");
    outlives("builtin.Option(&u8)", "let g = lend(f); return .some(g.get());");
}

TEST_CASE("One variant's payload isn't written over another's that has something to drop") {
    constexpr std::string_view EITHER{"const Either = union(enum) { file: File, n: u8 };\n"};
    rejects(fmt::format("{}pub const run = fn(e: &mut Either): void {{ e.n = 1; }};\n", EITHER),
            error::PAYLOAD_OVERWRITTEN,
            1,
            44);
    accepts(fmt::format("{}pub const run = fn(e: &mut Either): void {{ e = .{{ .n = 1 }}; }};\n",
                        EITHER));
    accepts(fmt::format("{}pub const run = fn(): void {{\n    let mut e: Either = undefined;\n"
                        "    e.n = 1;\n}};\n",
                        EITHER));
}

TEST_CASE("An arm can't take a part out of a value whose own drop needs it") {
    constexpr std::string_view OWN{
        "const Own = struct { f: File };\n"
        "impl Drop for Own { pub const drop = fn(&mut self): void { _ = self; }; }\n"
        "const make = fn(): Own { return .{ .f = open(1) }; };\n"};
    rejects(fmt::format("{}pub const run = fn(): void {{ match (make()) {{ .{{ .f = |x| }} => "
                        "{{ _ = x; }} }} }};\n",
                        OWN),
            error::ILLEGAL_MOVE,
            3,
            29);
    accepts(
        fmt::format("{}pub const run = fn(): i32 {{ return match (make()) {{ .{{ .f = |&x| }} => "
                    "x.fd }}; }};\n",
                    OWN));
}

TEST_CASE("An element of a mutable array is as move-only as its type") {
    rejects("pub const run = fn(files: &mut [2]File): i32 { return take(files[0]); };\n",
            error::MOVE_ONLY_COPY,
            0,
            64);
}

TEST_CASE("A borrow of a temporary ends with its statement or its condition") {
    const auto warnings{[](std::string_view body) {
        return regions_of(fmt::format(
            "const List = struct {{ items: []'self i32 }};\n"
            "impl Drop for List {{ pub const drop = fn(&mut self): void {{ _ = self; }}; }}\n"
            "const list = fn(items: []'static i32): List {{ return .{{ .items = items }}; }};\n"
            "const ONE: [1]i32 = .{{ 1 }};\n{}",
            body));
    }};
    const auto outlived{warnings("pub const run = fn(): i32 {\n    let mut n: i32 = 0;\n"
                                 "    for (list(ONE[..]).items) |x| {\n        n += x;\n    }\n"
                                 "    return n;\n};\n")};
    REQUIRE(outlived.errors.size() == 1);
    const auto& reported{*outlived.errors.begin()};
    CHECK(reported.get_error() == error::BORROW_OUTLIVED);
    REQUIRE(reported.get_fixes().size() == 1);
    CHECK(reported.get_fixes()[0].edits.size() == 2);
    CHECK(warnings("pub const run = fn(): usize { return list(ONE[..]).items.len; };\n")
              .errors.empty());
}

TEST_CASE("What a cancelled wait drops is still lent on the way past it") {
    const auto found{
        regions_of("const wait = async fn(): i32 { return 1; };\n"
                   "const Reader = struct<'r> { from: &'r mut File };\n"
                   "pub const run = async fn(): i32 {\n    let mut f = open(1);\n"
                   "    let r: Reader = .{ .from = &mut f };\n    let n = wait().await;\n"
                   "    return r.from.fd + n;\n};\n")};
    CHECK(found.errors.empty());
}

TEST_CASE("Memory a value says is its own needs a `drop` to free it") {
    helpers::expect_diagnostics("pub const List = struct { items: []'self mut u8 };\n"
                                "pub let LIST: List = undefined;\n",
                                sema::diagnostic{error::MISSING_DROP, std::pair{0UZ, 17UZ}});
    helpers::expect_accepted("pub const List = struct { items: []'self mut u8 };\n"
                             "impl builtin.Drop for List {\n"
                             "    pub const drop = fn(&mut self): void { _ = self; };\n}\n"
                             "pub let LIST: List = undefined;\n");
}

TEST_CASE("Capturing a part by value from behind a reference copies it") {
    constexpr auto COPY{error::MOVE_ONLY_COPY};
    rejects("pub const run = fn(o: &builtin.Option(File)): i32 {\n"
            "    return match (o) { .some(|f|) => f.fd, .none => 0 };\n};\n",
            COPY,
            1,
            30);
    rejects("pub const run = fn(o: &builtin.Option(File)): i32 {\n"
            "    if (o) |f| return f.fd;\n    return 0;\n};\n",
            COPY,
            1,
            12);
    rejects("const Slot = struct { file: builtin.Option(File) };\n"
            "pub const run = fn(s: &Slot): i32 {\n"
            "    return match (s.file) { .some(|f|) => f.fd, .none => 0 };\n};\n",
            COPY,
            2,
            35);
    rejects("pub const run = fn(): i32 {\n    let o: builtin.Option(File) = .some(open(1));\n"
            "    let go = fn(): i32 |&o| { if (o) |f| return f.fd; return 0; };\n"
            "    return go();\n};\n",
            COPY,
            2,
            38);
    // By reference each is read where it is
    accepts("const Slot = struct { file: builtin.Option(File) };\n"
            "pub const run = fn(s: &mut Slot, o: &builtin.Option(File)): i32 {\n"
            "    let go = fn(): i32 |&s| { if (s.file) |&f| return f.fd; return 0; };\n"
            "    if (o) |&f| return f.fd + go();\n"
            "    return match (s.file) { .some(|&f|) => f.fd, .none => 0 };\n};\n");
}

TEST_CASE("Testing a value known at compile time leaves the move checks on") {
    helpers::expect_diagnostics("const Side = union(enum) { a: u32, b: u32 };\n"
                                "const side = fn(): Side { return .{ .a = 4 }; };\n"
                                "const bump = fn(n: &mut u32): void { n += 1; };\n"
                                "@[move_only] const Held = struct { v: u32 };\n"
                                "pub const run = fn(n: &mut u32): u32 {\n"
                                "    let h: Held = .{ .v = 1 };\n"
                                "    match (side()) { .a(|_|) => bump(n), .b => {} }\n"
                                "    let k = move h;\n"
                                "    return h.v + k.v;\n};\n",
                                sema::diagnostic{error::READ_OF_UNDEFINED, std::pair{8UZ, 12UZ}});
}

TEST_CASE("A vector filled lane by lane holds a value") {
    helpers::expect_accepted("pub const run = fn(from: []bool): @Vector(4, bool) {\n"
                             "    let mut v: @Vector(4, bool) = undefined;\n"
                             "    for (0..4) |i| {\n        v[i] = from[i];\n    }\n"
                             "    return v;\n};\n");
}

namespace {

// The code of the one error analysis reports for `body`
[[nodiscard]] auto code_of(std::string_view body) -> error {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}", PRELUDE, body));
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    return found.errors.begin()->get_error();
}

} // namespace

TEST_CASE("What would leave a value without an owner, or give it two, is refused") {
    CHECK(code_of("pub const run = fn(): void { let mut a: [2]File = .{ open(1), open(2) }; a[0] = "
                  "undefined; };\n") == error::ILLEGAL_MOVE);
    CHECK(code_of("pub const run = fn(r: &mut File): void { r = undefined; };\n") ==
          error::ILLEGAL_MOVE);
    CHECK(
        code_of(
            "pub const run = fn(a: &mut [2]File): void { a[0..2] = .{ open(5), open(6) }; };\n") ==
        error::MOVE_ONLY_COPY);
    CHECK(
        code_of(
            "let mut held: File = undefined;\npub const run = fn(): void { held = open(1); };\n") ==
        error::UNDROPPABLE_FIELD);
    CHECK(code_of("pub const run = fn(): i32 { let f = open(1); let g: dyn Fn(): i32 = fn(): i32 "
                  "|move f| { return f.fd; }; return g(); };\n") == error::ILLEGAL_MOVE);
    CHECK(code_of("pub const run = fn(d: &mut dyn Drop): void { d.drop(); };\n") ==
          error::DIRECT_DROP_CALL);
    CHECK(code_of("pub const run = fn(yes: bool): File { return blk: { let a = open(1); if (yes) { "
                  "break :blk a; } _ = take(a); break :blk open(2); }; };\n") ==
          error::MOVE_ONLY_COPY);
}

TEST_CASE("`continue` has no turn to go on to in the `else` of a loop that unwraps") {
    CHECK(code_of("const next = fn(): builtin.Option(i32) { return .none; };\n"
                  "pub const run = fn(): void { outer: while (next()) |v| { _ = v; } else { "
                  "continue :outer; } };\n") == error::ILLEGAL_CONTROL_FLOW);
}

TEST_CASE("The drops of a value's other parts count when one was moved out") {
    const auto found{regions_of(
        "const Guard = struct<'r> { f: &'r File };\n"
        "impl Drop for Guard { pub const drop = fn(&mut self): void { _ = self.f.fd; }; }\n"
        "const Pair = struct<'r> { a: Guard<'r>, b: Guard<'r> };\n"
        "pub const run = fn(): void {\n"
        "    let first = open(1);\n"
        "    let mut two: Pair = .{ .a = .{ .f = &first }, .b = .{ .f = &first } };\n"
        "    let last = open(2);\n"
        "    two.b = .{ .f = &last };\n"
        "    builtin.drop(move two.a);\n"
        "};\n")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_error() == error::BORROW_OUTLIVED);
}

TEST_CASE("A borrow used after a `yield` is of a local that is still there") {
    const auto found{regions_of("pub const count = gen fn(): i32 {\n"
                                "    let f = open(4);\n"
                                "    let r = &f;\n"
                                "    yield r.fd;\n"
                                "    yield r.fd + 1;\n"
                                "};\n")};
    CHECK(found.errors.empty());
}

TEST_CASE("An array that isn't known to be filled can't be given items to drop") {
    CHECK(
        code_of("pub const run = fn(v: []i32): void { let mut o: [3]File = undefined; for (v, 0..) "
                "|x, i| { o[i] = open(x); } };\n") == error::UNDROPPABLE_FIELD);
    CHECK(code_of("pub const run = fn(n: usize): void { let mut o: [3]File = undefined; let mut i: "
                  "usize = 0; while (i < n) : (i += 1) { o[i] = open(1); } };\n") ==
          error::UNDROPPABLE_FIELD);
    CHECK(code_of("pub const run = fn(): void { let mut o: [2]File = undefined; o[0] = open(1); "
                  "};\n") == error::UNDROPPABLE_FIELD);
    // A `?` partway leaves the ones before it
    CHECK(code_of(
              "const made = fn(ok: bool): builtin.Result(File, i32) { return if (ok) .ok(open(1)) "
              "else .err(1); };\npub const run = fn(ok: bool): builtin.Result(i32, i32) { let mut "
              "o: [2]File = undefined; for (0..2) |i| { o[i] = made(ok)?; } return .ok(o[0].fd); "
              "};\n") == error::UNDROPPABLE_FIELD);
    accepts("pub const run = fn(): i32 { let mut o: [2]File = undefined; for (0..2) |i| { o[i] = "
            "open(1); } return o[0].fd; };\n");
    accepts("pub const run = fn(): i32 { let mut o: [2]File = undefined; o[0] = open(1); o[1] = "
            "open(2); return o[0].fd; };\n");
}

TEST_CASE("No derive is offered that would be refused, whatever an interface is called") {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME,
               "pub const Shared = interface { pub const at = fn(&self): i32; };\n"
               "pub const Named = interface { pub const name = fn(&self): usize { return 7; }; };\n"
               "impl Shared for i32 { pub const at = fn(&self): i32 { return *self; }; }\n"
               "const Thing = struct { value: i32 };\n"
               "const show = fn(x: impl Named): usize { return x.name(); };\n"
               "pub const run = fn(t: Thing): usize { return show(t); };\n");
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_error() == error::UNSATISFIED_BOUND);
    CHECK(found.errors.begin()->get_fixes().empty());
}

} // namespace ghoti::tests
