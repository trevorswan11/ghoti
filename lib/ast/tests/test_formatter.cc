#include <filesystem>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/formatter.hh"
#include "module/stdlib.hh"
#include "support/path_utils.hh"
#include "support/test.hh"

namespace ghoti::tests {

using helpers::format_source;
using helpers::round_trips;

TEST_CASE("formatter round-trips simple declarations") {
    CHECK(format_source(R"(const version = "0.0.1";)") == "const version = \"0.0.1\";\n");
    CHECK(format_source("pub  const   x:i32=42;") == "pub const x: i32 = 42;\n");
    CHECK(format_source("const SIZE=2uz;") == "const SIZE = 2uz;\n");
    CHECK(format_source("let mut a = 3u32;") == "let mut a = 3u32;\n");
    CHECK(format_source("let mut a = 1i64;") == "let mut a = 1i64;\n");
    CHECK(format_source("let mut a = 2.3;") == "let mut a = 2.3;\n");
    CHECK(format_source("let mut a = 'a';") == "let mut a = 'a';\n");
}

TEST_CASE("formatter keeps the 'c' of a C header import") {
    CHECK(format_source("import   c  \"sqlite3.h\"   as sqlite;") ==
          "import c \"sqlite3.h\" as sqlite;\n");
    CHECK(format_source("pub import c \"api.h\" as api;") == "pub import c \"api.h\" as api;\n");
    // Without a file after it, `c` is the module being imported
    CHECK(format_source("import  c;") == "import c;\n");
    CHECK(format_source("import c as lib;") == "import c as lib;\n");
}

TEST_CASE("formatter keeps the attribute list of an import beside it") {
    CHECK(format_source("@[ link(\"sqlite3\") ]   import c \"sqlite3.h\" as sqlite;") ==
          "@[link(\"sqlite3\")] import c \"sqlite3.h\" as sqlite;\n");
    CHECK(format_source("@[link(\"z\")]\npub import c \"zlib.h\" as z;") ==
          "@[link(\"z\")] pub import c \"zlib.h\" as z;\n");
}

TEST_CASE("formatter keeps a @[cfg] predicate as @cfg's is written") {
    CHECK(format_source("@[ cfg(os==.windows) ]  const a = 1;") ==
          "@[cfg(os == .windows)] const a = 1;\n");
    CHECK(format_source("@[cfg(feature.fast and ptr_bits == 64)] import \"fast.gh\" as fast;") ==
          "@[cfg(feature.fast and ptr_bits == 64)] import \"fast.gh\" as fast;\n");
}

TEST_CASE("formatter keeps the attribute list of an impl beside it") {
    CHECK(
        format_source("@[ testing ]\nimpl  Show for P {\npub const show = fn(self): void {};\n}") ==
        "@[testing] impl Show for P {\n    pub const show = fn(self): void {};\n}\n");
    CHECK(format_source("@[cfg(os == .linux)] impl P {}") == "@[cfg(os == .linux)] impl P {}\n");
}

TEST_CASE("formatter writes an opaque's body as it does a struct's members") {
    CHECK(format_source("const   File = opaque {\npub const close = fn(&mut self): void {};\n};") ==
          "const File = opaque {\n    pub const close = fn(&mut self): void {};\n};\n");
    CHECK(format_source("const E = opaque{};") == "const E = opaque {};\n");
    CHECK(format_source("const P = ^mut opaque;") == "const P = ^mut opaque;\n");
}

TEST_CASE("formatter counts what follows a group on its line when deciding to break it") {
    // Flat, the parameters fit, but the return type after them would end past column 100
    CHECK(format_source("pub const open = fn(path: [:0]u8, access: u32, share: u32, disposition: "
                        "u32, flags: u32): R(Handle) {\n    return;\n};\n") ==
          "pub const open = fn(\n"
          "    path: [:0]u8,\n"
          "    access: u32,\n"
          "    share: u32,\n"
          "    disposition: u32,\n"
          "    flags: u32,\n"
          "): R(Handle) {\n"
          "    return;\n"
          "};\n");
    // An attribute moves to its own line before the declaration breaks
    CHECK(format_source("@[testing] const check_fmt_err = fn(value: auto, spec: std.fmt.Spec, "
                        "expected: std.fmt.Error): void {\n    return;\n};\n") ==
          "@[testing]\n"
          "const check_fmt_err = fn(value: auto, spec: std.fmt.Spec, expected: std.fmt.Error): "
          "void {\n"
          "    return;\n"
          "};\n");
}

TEST_CASE("formatter doesn't break a line just for its trailing comment") {
    constexpr std::string_view src{
        "pub const INVALID: Handle = @ptrFromInt(Handle, @bitCast(usize, -1z)); // "
        "(HANDLE)(LONG_PTR)-1, a comment long enough to pass column 100\n"};
    CHECK(format_source(src) == src);
}

TEST_CASE("formatter round-trips type aliases spelled only as types") {
    const auto src{GENERATE(as<std::string_view>{},
                            "const D = &dyn I;\n",
                            "const P = ^mut dyn I(Out = i32, Err = u8);\n",
                            "const C = &dyn Conv(i32);\n",
                            "const C = &dyn io.Conv(i32, []u8, 3)(Out = u8);\n",
                            "const C = &dyn make(i32).Conv;\n",
                            "const f = fn(v: impl Conv(i32)(Out = u8)): void {};\n",
                            "const H = ^mut opaque;\n",
                            "const T = type;\n",
                            "const N = noreturn;\n",
                            "const F = ^fn(a: i32) callconv(.win64): i32;\n")};
    CHECK(format_source(src) == src);
    round_trips(src);
}

TEST_CASE("formatter round-trips types computed by expressions") {
    const auto src{
        GENERATE(as<std::string_view>{},
                 "const f = fn(x: if (W) i64 else i32): if (W) i64 else i32 {\n    return x;\n};\n",
                 "let a: blk: {\n    break :blk u8;\n} = 200;\n",
                 "let b: &TYPES[0] = c;\n",
                 "let d: [2]if (W) i64 else i32 = e;\n")};
    CHECK(format_source(src) == src);
    round_trips(src);
}

TEST_CASE("formatter preserves numeric literal base, separators, and suffix verbatim") {
    CHECK(format_source("let mut a = 0x2Fuz;") == "let mut a = 0x2Fuz;\n");
    CHECK(format_source("let mut a = 0b00_11_00_11;") == "let mut a = 0b00_11_00_11;\n");
    CHECK(format_source("let mut a = 1_000_000;") == "let mut a = 1_000_000;\n");
    CHECK(format_source("let mut a = 0o17u64;") == "let mut a = 0o17u64;\n");
    CHECK(format_source("let mut a = 2.5e10;") == "let mut a = 2.5e10;\n");
    CHECK(format_source(R"(let mut a = '\n';)") == "let mut a = '\\n';\n");
}

TEST_CASE("formatter preserves grouping parens the author wrote") {
    CHECK(format_source("_ = (a + b) * c;") == "_ = (a + b) * c;\n");
    CHECK(format_source("_ = a + b * c;") == "_ = a + b * c;\n");
    CHECK(format_source("_ = ((a));") == "_ = ((a));\n");
    CHECK(format_source("_ = (*arr[i][j]);") == "_ = (*arr[i][j]);\n");
    CHECK(format_source("const x = (a);") == "const x = (a);\n");
}

TEST_CASE("formatter round-trips operator expressions") {
    CHECK(format_source("a <= b or c == d and e;") == "a <= b or c == d and e;\n");
    CHECK(format_source("a or b[3uz] == !c;") == "a or b[3uz] == !c;\n");
    CHECK(format_source("A.B.C;") == "A.B.C;\n");
    CHECK(format_source("a.b;") == "a.b;\n");
    CHECK(format_source("a..b;") == "a..b;\n");
    CHECK(format_source("a..=b;") == "a..=b;\n");
    CHECK(format_source("&a; &mut b; *a; ^mut c;") == R"(&a;
&mut b;
*a;
^mut c;
)");
    CHECK(format_source("i += 1;") == "i += 1;\n");
}

TEST_CASE("formatter round-trips `mut?` types, operators, and captures") {
    const auto src{GENERATE(as<std::string_view>{},
                            R"(const at = fn(&mut? self, i: usize): &mut? T {
    return &mut? self.items[i];
};
)",
                            R"(const f = fn(s: []mut? u8, a: &mut? [4]u8): ^mut? u8 {
    return ^mut? s[0];
};
)",
                            R"(const F = fn(x: &mut? i32): &mut? i32;
)",
                            R"(const g = fn(s: []mut? i32): void {
    for (s) |&mut? e| {
        _ = e;
    }
};
)")};
    CHECK(format_source(src) == src);
    round_trips(src);
}

TEST_CASE("formatter round-trips `if` / `while` unwrap captures") {
    const auto src{GENERATE(as<std::string_view>{},
                            R"(if (opt) |v| {
    use(v);
} else {
    none();
}
)",
                            R"(if (res) |&mut v| {
    ok(v);
} else |e| {
    log(e);
}
)",
                            R"(const n = if (parse(s)) |v| v else |_| 0;
)",
                            R"(while (it.next()) |item| : (i += 1) {
    use(item);
} else |err| {
    log(err);
}
)",
                            R"(if (a) |x| {} else |e| if (b) |y| {} else {}
)")};
    CHECK(format_source(src) == src);
    round_trips(src);
}

TEST_CASE("formatter round-trips postfix unwrap operators") {
    CHECK(format_source("a?;") == "a?;\n");
    CHECK(format_source("a!;") == "a!;\n");
    CHECK(format_source("foo(x)?;") == "foo(x)?;\n");

    // `?` and `!` bind tighter than `.`, so no parens are re-inserted
    CHECK(format_source("a.b?;") == "a.b?;\n");
    CHECK(format_source("a?.b;") == "a?.b;\n");
    CHECK(format_source("foo()?.bar!;") == "foo()?.bar!;\n");
    CHECK(format_source("_ = a? + b;") == "_ = a? + b;\n");

    // author-written grouping parens survive
    CHECK(format_source("(a + b)?;") == "(a + b)?;\n");
}

TEST_CASE("formatter round-trips leaf statements") {
    CHECK(format_source("import std;") == "import std;\n");
    CHECK(format_source(R"(pub import "ast/node.p" as node;)") ==
          "pub import \"ast/node.p\" as node;\n");
    CHECK(format_source("const T = i32;") == "const T = i32;\n");
    CHECK(format_source("pub const a = ^^i32;") == "pub const a = ^^i32;\n");
    CHECK(format_source("break :blk a;") == "break :blk a;\n");
    CHECK(format_source("continue;") == "continue;\n");
    CHECK(format_source("return enum { RED };") == "return enum { RED };\n");
    CHECK(format_source("_ = enum { RED, _ };") == "_ = enum { RED, _ };\n");
    CHECK(format_source("defer 3;") == "defer 3;\n");
}

TEST_CASE("formatter round-trips types") {
    CHECK(format_source("let mut a: []i32 = undefined;") == "let mut a: []i32 = undefined;\n");
    CHECK(format_source("let mut a: std.ArrayList(u8) = undefined;") ==
          "let mut a: std.ArrayList(u8) = undefined;\n");
    CHECK(format_source("let mut a: List(i32) = undefined;") ==
          "let mut a: List(i32) = undefined;\n");
    CHECK(format_source("let mut v: volatile i32 = 42;") == "let mut v: volatile i32 = 42;\n");
    CHECK(format_source("let mut f: ^fn(x: &a, y: ^mut B, ...): ^E = undefined;") ==
          "let mut f: ^fn(x: &a, y: ^mut B, ...): ^E = undefined;\n");
    CHECK(format_source("let mut a: [N:0]u8 = undefined;") == "let mut a: [N:0]u8 = undefined;\n");
    CHECK(format_source("let mut w: &dyn Writer = undefined;") ==
          "let mut w: &dyn Writer = undefined;\n");
    CHECK(format_source("let mut w: ^mut dyn io.Writer = undefined;") ==
          "let mut w: ^mut dyn io.Writer = undefined;\n");
    CHECK(format_source("let mut it: &dyn Iterator(Item = u8) = undefined;") ==
          "let mut it: &dyn Iterator(Item = u8) = undefined;\n");
    CHECK(format_source("let mut m: &dyn Map(Key = []u8, Value = i32) = undefined;") ==
          "let mut m: &dyn Map(Key = []u8, Value = i32) = undefined;\n");
}

TEST_CASE("formatter keeps a field's `mut` after its `pub` and attributes") {
    CHECK(format_source("const S = struct { mut   a: u32, pub  mut b: u8, c: u8 };") ==
          "const S = struct { mut a: u32, pub mut b: u8, c: u8 };\n");
    CHECK(format_source("const S = struct { @[align(8)]  mut a: u32 = 1 };") ==
          "const S = struct { @[align(8)] mut a: u32 = 1 };\n");
    CHECK(format_source("const S = struct {\n    mut a: u32,\n    const B = 1;\n};") ==
          "const S = struct {\n    mut a: u32,\n\n    const B = 1;\n};\n");
}

TEST_CASE("formatter keeps a negative impl's `!` beside its interface") {
    CHECK(format_source("impl  ! Show for P {\n}") == "impl !Show for P {}\n");
    CHECK(format_source("impl(T: type) !a.Send for Box(T) where T: Marked {}") ==
          "impl(T: type) !a.Send for Box(T) where T: Marked {}\n");
    CHECK(format_source("const b = @implements(P, ! Show);") ==
          "const b = @implements(P, !Show);\n");
}

TEST_CASE("formatter keeps `!I` in bounds and interface requirements") {
    CHECK(format_source("const f = fn(comptime T: type): void where T: A + ! b.Send {};") ==
          "const f = fn(comptime T: type): void where T: A + !b.Send {};\n");
    CHECK(format_source("const f = fn(x: impl (Show + ! Send), y: &impl !Sync): void {};") ==
          "const f = fn(x: impl (Show + !Send), y: &impl !Sync): void {};\n");
    CHECK(format_source("const Rooted = interface : Base + ! Send {};") ==
          "const Rooted = interface : Base + !Send {};\n");
    CHECK(format_source("impl(T: type) Local for T where T: !Send {}") ==
          "impl(T: type) Local for T where T: !Send {}\n");
}

TEST_CASE("formatter keeps `impl` bounds with associated types, and `impl` return types") {
    CHECK(format_source("const f = fn(s: &impl Src(Item = i32)): void {};") ==
          "const f = fn(s: &impl Src(Item = i32)): void {};\n");
    CHECK(format_source("const f = fn(s: impl (a.Src(Item = i32) + B)): void {};") ==
          "const f = fn(s: impl (a.Src(Item = i32) + B)): void {};\n");
    CHECK(format_source(
              "const f = fn(comptime T: type): void where T: Src(Item = i32, E = u8) {};") ==
          "const f = fn(comptime T: type): void where T: Src(Item = i32, E = u8) {};\n");
    CHECK(format_source("const f = fn(): impl Src { return 3; };") ==
          "const f = fn(): impl Src {\n    return 3;\n};\n");
    CHECK(format_source("const f = fn(): impl (A + Src(Item = i32)) { return 3; };") ==
          "const f = fn(): impl (A + Src(Item = i32)) {\n    return 3;\n};\n");
    CHECK(format_source("const f = fn(x: impl Gen(i32)): void {};") ==
          "const f = fn(x: impl Gen(i32)): void {};\n");
}

TEST_CASE("formatter lays out a function body with K&R braces") {
    CHECK(format_source("pub const main = fn(): i32 { return 0; };") ==
          R"(pub const main = fn(): i32 {
    return 0;
};
)");
    CHECK(format_source("const f = fn(): void {};") == "const f = fn(): void {};\n");
}

TEST_CASE("formatter keeps a parameter's attribute list ahead of it") {
    round_trips("const keep = fn(@[releases] f: impl Fn(): void, n: u32): void {};\n");
    round_trips("const Scope = struct {\n"
                "    pub const spawn = fn(&mut self, @[releases] f: impl Fn(): auto): void {};\n"
                "};\n");
    CHECK(format_source("const keep = fn(@[ releases ]f: impl Fn(): void): void {};") ==
          "const keep = fn(@[releases] f: impl Fn(): void): void {};\n");
}

TEST_CASE("formatter round-trips a comptime parameter modifier") {
    CHECK(format_source("const f = fn(comptime n: i32, x: i32): i32 { return x; };") ==
          "const f = fn(comptime n: i32, x: i32): i32 {\n    return x;\n};\n");
}

TEST_CASE("formatter keeps small aggregates inline and breaks ones with bodies") {
    CHECK(format_source("const P = struct { x: i32, y: i32 };") ==
          "const P = struct { x: i32, y: i32 };\n");
    CHECK(format_source("const U = union(enum) { a: i32, b: i32 };") ==
          "const U = union(enum) { a: i32, b: i32 };\n");
    CHECK(format_source("const E = enum : u64 { A = 1u64, B, C };") ==
          "const E = enum : u64 { A = 1u64, B, C };\n");
    CHECK(format_source("const P = packed  struct( u8 ) { a: u3, b: u5 };") ==
          "const P = packed struct(u8) { a: u3, b: u5 };\n");
    CHECK(format_source("const W = packed union(i16) { a: i16, b: u8 };") ==
          "const W = packed union(i16) { a: i16, b: u8 };\n");

    CHECK(format_source("const S = struct { x: i32, const m = fn(): i32 { return x; }; };") ==
          R"(const S = struct {
    x: i32,

    const m = fn(): i32 {
        return x;
    };
};
)");
}

TEST_CASE("formatter puts a hard line after top level functions and structs") {
    CHECK(format_source("const f = fn(): void {};\nconst g = fn(): void {};") ==
          R"(const f = fn(): void {};

const g = fn(): void {};
)");

    CHECK(
        format_source("test \"yeah this is epic\"{ @expect(a == b); }\nconst g = fn(): void {};") ==
        R"(test "yeah this is epic" {
    @expect(a == b);
}

const g = fn(): void {};
)");

    CHECK(format_source("pub const main = fn(): i32 { return 0; };\nconst x = 42;") ==
          R"(pub const main = fn(): i32 {
    return 0;
};

const x = 42;
)");

    CHECK(format_source("const S = struct { x: i32 };\nconst f = fn(): void {};") ==
          R"(const S = struct { x: i32 };

const f = fn(): void {};
)");

    CHECK(format_source("const a = 1;\nconst b = 2;") == "const a = 1;\nconst b = 2;\n");
}

TEST_CASE("formatter puts a hard line between fields and members in aggregates") {
    CHECK(
        format_source("const U = union(enum) { a: i32, const b = fn(&self, a: A): C { c; }; };") ==
        R"(const U = union(enum) {
    a: i32,

    const b = fn(&self, a: A): C {
        c;
    };
};
)");

    CHECK(
        format_source("const E = enum : i64 { A = 2i64, const b = fn(&self, a: A): C { c; }; };") ==
        R"(const E = enum : i64 {
    A = 2i64,

    const b = fn(&self, a: A): C {
        c;
    };
};
)");
}

TEST_CASE("formatter lays out if / match") {
    CHECK(format_source("if (a) { b(); } else { c(); };") == R"(if (a) {
    b();
} else {
    c();
};
)");

    CHECK(format_source("const r = match (u) { .a => 1, .b => 2 };") ==
          "const r = match (u) { .a => 1, .b => 2 };\n");

    CHECK(format_source("const r = match (n) { 1..8 => 1, _ => 0 };") ==
          "const r = match (n) { 1..8 => 1, _ => 0 };\n");

    CHECK(format_source("const r = match (n) { 1, 2, 3 => 1, _ => 0 };") ==
          "const r = match (n) { 1, 2, 3 => 1, _ => 0 };\n");

    CHECK(format_source("const r = match (u) { .a, .b, => 1, _ => 0 };") ==
          R"(const r = match (u) {
    .a,
    .b,
    => 1,
    _ => 0,
};
)");

    CHECK(format_source("const r = match comptime (T) { i32 => 1, _ => 0 };") ==
          "const r = match comptime (T) { i32 => 1, _ => 0 };\n");

    CHECK(format_source("match (u) { .a(|&mut v|) => { v = 1; }, _ => {}, };") == R"(match (u) {
    .a(|&mut v|) => {
        v = 1;
    },
    _ => {},
};
)");
}

TEST_CASE("formatter round-trips nested patterns and guards") {
    const auto arm{GENERATE(as<std::string_view>{},
                            ".ok(.some(|raw|)) => use(raw),",
                            ".ok(.none), .err => fallback(),",
                            ".{ .x = 0, .y = |y| } => y,",
                            ".{ .x = |&mut x|, .y = _ } => x,",
                            ".{ |first|, _, |^last| } => first,",
                            "Shape.circle(|r|) => r,",
                            "Point{ .x = 1..=5, .y = ..0 } => 1,",
                            ".ok(.some(.{ .len = 1.. } |raw|)) => raw,",
                            ".{ .a = |&mut? a| } => a,",
                            "1.. if n > 2 => 3,",
                            ".{ .x = |x| } if x > 0 and ready() => x,",
                            "a, b if c => 4,",
                            "|whole| => whole,",
                            "_ if n == 1 => 6,",
                            "b[c | d] => 7,")};
    round_trips(fmt::format("match (n) {{\n    {}\n}};", arm));
}

TEST_CASE("formatter round-trips destructuring") {
    const auto src{
        GENERATE(as<std::string_view>{},
                 "let .{ .x = |x|, .y = |y| } = p;",
                 "let mut .{ |a|, _, |c| } = triple;",
                 "const .{ .bits = |bits| } = @typeInfo(T).int;",
                 "comptime let mut .{ .a = |a| } = v;",
                 "pub const .{ .major = |major| } = version;",
                 "let .{ .x = |x| }: P = .{ .x = 1 };",
                 "let Point{ .x = |x| } = p;",
                 "let Shape.circle(|r|) = s else return;",
                 "let .ok(|v|) = parse(s) else {\n    return;\n}",
                 "let .ok(|v|) = parse(s) else |e| {\n    return e;\n}",
                 "let .ok(|v|) = parse(s) else |.err(|e|)| return e;",
                 "let .ok(|v|) = parse(s) else |_| return;",
                 "for (points) |.{ .x = |x|, .y = |y| }| {\n    plot(x, y);\n}",
                 "for (a, b) |.{ |c| }, d| {\n    e;\n}",
                 "if (opt) |.{ .x = |x| }| {\n    use(x);\n} else {\n    none();\n}",
                 "if (res) |v| {\n    ok(v);\n} else |.{ .code = |c| }| {\n    bad(c);\n}",
                 "while (it.next()) |.{ .x = |&mut x| }| {\n    x = 1;\n}")};
    round_trips(src);
}

TEST_CASE("formatter round-trips an unroll arm") {
    const auto src{GENERATE(as<std::string_view>{},
                            "_ = match (c) {\n    .red => 1,\n    unroll |x| => weight(x),\n};",
                            "match (u) {\n    unroll |&mut x| => x.reset(),\n}")};
    round_trips(src);
}

TEST_CASE("formatter does not double-terminate a jump-statement match arm") {
    round_trips("match (u) { .a => return 1, .b => return 2 };");
    round_trips("match (u) { .a => break :l 1, .b => continue, };");
    round_trips(R"(const f = fn(u: U, w: i32): i32 {
    match (u) {
        .a(|v|) => if (v <= w) return match (v) {
            0 => 1,
            _ => 2,
        },
        .b => return match (w) {
            0 => 1,
            _ => 2,
        },
    }
    return 0;
};
)");
}

TEST_CASE("formatter keeps a trailing comment after an inline match statement") {
    CHECK(format_source("_ = match (f()) { .a => 1, .b => 2 }; // note\n") ==
          "_ = match (f()) { .a => 1, .b => 2 }; // note\n");
    CHECK(format_source(R"(const f = fn(): i32 {
    @expect(match (g()) { .ok(|n|) => n == 4, .err => false }); // only 4 available
    @expect(match (g()) { .ok(|n|) => n == 0, .err => false }); // EOF
    return 0;
};
)") == R"(const f = fn(): i32 {
    @expect(match (g()) { .ok(|n|) => n == 4, .err => false }); // only 4 available
    @expect(match (g()) { .ok(|n|) => n == 0, .err => false }); // EOF
    return 0;
};
)");
}

TEST_CASE("formatter keeps a per-arm trailing comment on a multi-line match") {
    constexpr std::string_view source{R"(const r = match (u) {
    .a => 1, // first
    .b => 2, // second
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter does not double the terminator on a value-if or loop tail") {
    CHECK(
        format_source("const min = fn(a: auto, b: auto): auto { return if (a < b) a else b; };") ==
        R"(const min = fn(a: auto, b: auto): auto {
    return if (a < b) a else b;
};
)");
    CHECK(format_source("while (c) { a; } else return b;") == R"(while (c) {
    a;
} else return b;
)");
    CHECK(format_source("if (c) return x; else return y;") == "if (c) return x; else return y;\n");
}

TEST_CASE("formatter breaks a wide value if/else-if chain one arm per line") {
    const auto out{format_source(
        "const d: u32 = if (flags.exclusive) NEW else if (flags.create and flags.trunc) "
        "ALWAYS else if (flags.create) OPEN else EXISTING;",
        60)};
    CHECK(out == R"(const d: u32 = if (flags.exclusive) NEW
    else if (flags.create and flags.trunc) ALWAYS
    else if (flags.create) OPEN
    else EXISTING;
)");

    CHECK(format_source("const d = if (a) 1 else if (b) 2 else 3;") ==
          "const d = if (a) 1 else if (b) 2 else 3;\n");
}

TEST_CASE("formatter moves a wide if arm under its head before splitting the arm") {
    const auto out{format_source(
        "const d = if (precision + olength > min_exp) precision + olength - min_exp else 0;", 60)};
    CHECK(out == R"(const d = if (precision + olength > min_exp)
    precision + olength - min_exp
    else 0;
)");

    // The arm still splits once it is too wide on its own line
    const auto split{format_source(
        "const d = if (c) aaaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbb + cccccccccccccccc else 0;", 40)};
    CHECK(split == R"(const d = if (c)
    aaaaaaaaaaaaaaaa +
        bbbbbbbbbbbbbbbb +
        cccccccccccccccc
    else 0;
)");
}

TEST_CASE("formatter keeps a trailing comment on an interior if-chain arm") {
    constexpr std::string_view source{R"(const f = fn(): i32 {
    let d = if (aaaaaaaaaaaaaaaaaaaa) 1
        else if (bbbbbbbbbbbbbbbbbbbb) 2 // pick two
        else 3;
    return d;
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps a comment between an inline if's head and its value above the value") {
    constexpr std::string_view written{
        R"(const f = fn(comptime T: type, base: ^mut T, index: usize): ^mut T {
    let ptr: ^mut T = if (@sizeOf(T) == 0)
                // Test
                @ptrFromInt(^mut T, index + 1) else base - index;
    return ptr;
};
)"};
    constexpr std::string_view formatted{
        R"(const f = fn(comptime T: type, base: ^mut T, index: usize): ^mut T {
    let ptr: ^mut T = if (@sizeOf(T) == 0)
        // Test
        @ptrFromInt(^mut T, index + 1)
        else base - index;
    return ptr;
};
)"};
    CHECK(format_source(written) == formatted);
    CHECK(format_source(formatted) == formatted);
}

TEST_CASE("formatter keeps a comment between an if's closing brace and its else") {
    constexpr std::string_view source{R"(const f = fn(a: i32): i32 {
    if (a > 0) {
        return 1;
    }
    // the remaining cases
    // span two lines
    else if (a < 0) {
        return 2;
    } // trailing the brace
    else {
        // inside the else
        return 3;
    }
};
)"};
    CHECK(format_source(source) == source);
    CHECK(format_source("const f = fn(a: i32): i32 {\n    if (a > 0) {\n        return 1;\n    }\n"
                        "    else {\n        return 3;\n    }\n};\n") ==
          "const f = fn(a: i32): i32 {\n    if (a > 0) {\n        return 1;\n    } else {\n"
          "        return 3;\n    }\n};\n");
}

TEST_CASE("formatter preserves comments and blank lines inside a local @cfg block") {
    constexpr std::string_view source{R"(const f = fn(): i32 {
    @cfg (os == .windows) {
        // leading comment on the first statement
        let a = 1; // trailing on a

        // a blank line and a comment separate these
        let b = 2;
        return a + b;
    } else {
        return 0;
    }
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps a blank line between a comment and what follows it") {
    round_trips(R"(// header

const a = 1;
// next to b
/// doc on b
const b = 2;

const f = fn(): void {
    let x = 1;
    // section

    let y = 2;
    // tight
    let z = 3;
};
)");
}

TEST_CASE("formatter sets a declaration after a @cfg group apart by a blank line") {
    CHECK(format_source("@cfg(testing) {\n    const a = 1;\n}\nconst b = 2;\n") ==
          "@cfg (testing) {\n    const a = 1;\n}\n\nconst b = 2;\n");
    CHECK(format_source("@cfg(testing) {\n    const a = 1;\n}\n\n/// B\nconst b = 2;\n") ==
          "@cfg (testing) {\n    const a = 1;\n}\n\n/// B\nconst b = 2;\n");
    CHECK(format_source("const S = struct {\n    x: i32,\n\n    @cfg(testing) {\n        const a = "
                        "fn(): void {\n            return;\n        };\n    }\n    /// B\n    pub "
                        "const b = 2;\n};\n") ==
          "const S = struct {\n    x: i32,\n\n    @cfg (testing) {\n        const a = fn(): void "
          "{\n            return;\n        };\n    }\n\n    /// B\n    pub const b = 2;\n};\n");
    // Statements in a body keep to how they're written
    CHECK(format_source("const f = fn(): void {\n    @cfg(testing) {\n        g();\n    }\n    "
                        "return;\n};\n") ==
          "const f = fn(): void {\n    @cfg (testing) {\n        g();\n    }\n    return;\n};\n");
}

TEST_CASE("formatter keeps a file's @cfg(...); first, set apart from what it gates") {
    CHECK(format_source("//! Docs\n@cfg(os==.linux);\nimport std;\nconst a = 1;\n") ==
          "//! Docs\n@cfg (os == .linux);\n\nimport std;\nconst a = 1;\n");
    CHECK(format_source("// Why\n@cfg(os == .linux); // Linux only\n\n/// A\nconst a = 1;\n") ==
          "// Why\n@cfg (os == .linux); // Linux only\n\n/// A\nconst a = 1;\n");
    CHECK(format_source("@cfg(testing);\n") == "@cfg (testing);\n");
}

TEST_CASE("formatter keeps comments that close a @cfg block arm") {
    constexpr std::string_view source{R"(comptime {
    @cfg (a) {
        @cfg (b) {
            // only comment
        } else {
            let x = 1;
            // after the last statement
        }
    } else @cfg (b) {
        // first
        // second
    } else {}
    // after the group
}
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps comments inside aggregate @cfg groups") {
    constexpr std::string_view source{R"(const S = struct {
    a: i32,
    // before the group
    @cfg (os == .linux) {
        // leading the field
        uid: u32, // trailing the field
        // closing the arm
    } else {
        // only comment
    } // after the group

    @cfg (os == .linux) {
        const k = 1;
        // closing the member arm
    } else {}
};

const E = enum {
    A,
    @cfg (os == .windows) {
        B,
        // closing the variant arm
    }
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter lays out @cfgValue arms with several predicates") {
    round_trips(R"(const v = @cfgValue(
    arch == .wasm32, arch == .riscv64 => false,
    arch == .x86 => true,
    _ => @cfgValue(os == .macos => true, _ => false),
);
)");
    // A trailing comma before `=>` keeps one predicate per line
    round_trips(R"(const v = @cfgValue(
    arch == .wasm32,
    arch == .riscv64,
    => false,
    _ => true,
);
)");
}

TEST_CASE("formatter writes an inferred array size as _") {
    CHECK(format_source("[_]i32{};") == "[_]i32{};\n");
    CHECK(format_source("[_:0]^N{ a, b };") == "[_:0]^N{ a, b };\n");
}

TEST_CASE("formatter breaks a wide argument list") {
    const auto out{format_source(
        "callee(aaaaaaaaaa, bbbbbbbbbb, cccccccccc, dddddddddd, eeeeeeeeee, ffffffffff);", 40)};
    CHECK(out == R"(callee(
    aaaaaaaaaa,
    bbbbbbbbbb,
    cccccccccc,
    dddddddddd,
    eeeeeeeeee,
    ffffffffff,
);
)");
}

TEST_CASE("formatter force-breaks a parameter list that has a trailing comma") {
    CHECK(format_source("const f = fn(a: i32, b: i32,): void {};") == R"(const f = fn(
    a: i32,
    b: i32,
): void {};
)");

    round_trips("const f = fn(a: i32, b: i32,): void {};");
    round_trips("const x = @call(.never_inline, add, 1, 2);");
    round_trips("const y = @call(.always_tail, f, rest...);");

    CHECK(format_source("const S = struct { const m = fn(&self, x: i32,): void {}; };") ==
          R"(const S = struct {
    const m = fn(
        &self,
        x: i32,
    ): void {};
};
)");

    CHECK(format_source("const T = fn(a: i32, b: i32,): void;") == R"(const T = fn(
    a: i32,
    b: i32,
): void;
)");

    CHECK(format_source("const g = fn(a: i32, b: i32): void {};") ==
          "const g = fn(a: i32, b: i32): void {};\n");
}

TEST_CASE("formatter treats a trailing comma in any delimited list as a break hint") {
    CHECK(format_source("const S = struct { x: i32, y: i32, };") == R"(const S = struct {
    x: i32,
    y: i32,
};
)");
    CHECK(format_source("const U = union(enum) { a: i32, b: u8, };") == R"(const U = union(enum) {
    a: i32,
    b: u8,
};
)");
    CHECK(format_source("const E = enum : u8 { a, b, };") == R"(const E = enum : u8 {
    a,
    b,
};
)");
    CHECK(format_source("const E = enum { a, b, _, };") == R"(const E = enum {
    a,
    b,
    _,
};
)");
    CHECK(format_source("const x = f(a, b,);") == R"(const x = f(
    a,
    b,
);
)");
    CHECK(format_source("const p = P{ .a = 1, .b = 2, };") == R"(const p = P{
    .a = 1,
    .b = 2,
};
)");
    CHECK(format_source("const a = [2uz]i32{ 1, 2, };") == R"(const a = [2uz]i32{
    1,
    2,
};
)");
    CHECK(format_source("const y = match (n) { 1 => a, _ => b, };") == R"(const y = match (n) {
    1 => a,
    _ => b,
};
)");
    CHECK(format_source("const v: T(i32, u8,) = undefined;") == R"(const v: T(
    i32,
    u8,
) = undefined;
)");

    CHECK(format_source("const S = struct { x: i32, y: i32 };") ==
          "const S = struct { x: i32, y: i32 };\n");
    CHECK(format_source("const x = f(a, b);") == "const x = f(a, b);\n");

    round_trips("const S = struct { x: i32, y: i32, };");
    round_trips("const E = enum { a, b, };");
    round_trips("const x = f(a, b,);");
    round_trips("const p = P{ .a = 1, .b = 2, };");
    round_trips("const y = match (n) { 1 => a, _ => b, };");
    round_trips("impl(T: type,) Box(T) { const x = 1; }");
    round_trips("pub const main = fn(): void { for (arr,) |x,| { _ = x; } };");
}

TEST_CASE("formatter preserves a single blank line between items") {
    CHECK(format_source("const a = 1;\n\n\nconst b = 2;") == R"(const a = 1;

const b = 2;
)");
    CHECK(format_source("const a = 1;\nconst b = 2;") == "const a = 1;\nconst b = 2;\n");
    CHECK(format_source("const f = fn(): void { a();\n\n\n b(); };") == R"(const f = fn(): void {
    a();

    b();
};
)");
}

TEST_CASE("formatter preserves a single blank line between aggregate members") {
    constexpr std::string_view source{R"(const S = struct {
    pub x: u32,

    const T = u64;
    const mul = mul64;

    const bound = 21;

    const compute = fn(i: u32): u64 {
        return i;
    };
};
)"};
    CHECK(format_source(source) == source);

    CHECK(format_source("const S = struct {\n    const a = 1;\n\n\n    const b = 2;\n    const c = "
                        "3;\n};") == R"(const S = struct {
    const a = 1;

    const b = 2;
    const c = 3;
};
)");
}

TEST_CASE("formatter round trip: declarations and literals") {
    round_trips(R"(pub const version = "0.0.1";)");
    round_trips("const SIZE = 2uz;");
    round_trips("comptime let mut n = 2uz;");
    round_trips("let mut a: i32 = undefined;");
    round_trips("let mut v: volatile i32 = 42;");
    round_trips("const v: volatile i32 = 42;");
    round_trips("let mut a = 0x2Fuz; let mut b = 0b00_11_00_11; let mut c = 1_000; let mut d = "
                "2.3f32;");
    round_trips(R"('\n'; '\r'; '\t'; '\\'; '\''; '\0';)");
}

TEST_CASE("formatter round trip: operators and grouping") {
    round_trips("a <= b or c == d and e;");
    round_trips("a or b[3uz] == !c;");
    round_trips("(*arr[i][j]) = 2;");
    round_trips("_ = (a + b) * c;");
    round_trips("_ = a + b * c - d / e;");
    round_trips("_ = ((a));");
    round_trips("A.B.C; a.b; a..b; a..=b;");
    round_trips("&a; &mut b; *a; ^mut a; ^a;");
    round_trips("@as(i32, a); .a; .{ .a = 3 }; TT{ .adfasf = a }; .{};");
    round_trips("_ = a +% b - c *% d + e <<% f;");
    round_trips("_ = -%a;");
    round_trips("let mut x: u8 = 0; x +%= 1; x -%= 1; x *%= 2; x <<%= 1;");
    round_trips("_ = a +| b - c *| d + e <<| f -| g;");
    round_trips("let mut x: u8 = 0; x +|= 1; x -|= 1; x *|= 2; x <<|= 1;");
    round_trips(R"(_ = "a" ++ "b" ++ c;)");
}

TEST_CASE("formatter round trip: precedence and nesting are preserved") {
    round_trips("_ = a + b * c - d;");
    round_trips("_ = (a + b) * (c - d);");
    round_trips("_ = a and b or c and d;");
    round_trips("_ = a or (b or c) or d;");
    round_trips("_ = a - b - c;");
    round_trips("_ = a - (b - c);");
    round_trips("_ = !a and !(b or c);");
    round_trips("_ = *a.b[0].c;");
    round_trips("_ = &obj.field;");
    round_trips("_ = a.b.c().d[e].f;");
    round_trips("_ = (a + 1)..(b - 1);");
    round_trips("_ = x == y and (p or q);");
}

TEST_CASE("formatter round trip: functions and types") {
    round_trips("let mut f_ptr: ^fn(x: &a, y: ^mut B, ...): &[0x2uz][N]^E = undefined;");
    round_trips("fn(^mut this, a: A, b: ^B, ): i32 { c; };");
    round_trips("fn(self): i32 {};");
    round_trips("let mut cb: extern fn(a: i32) callconv(.c): i32 = undefined;");
    round_trips("let mut cb: ^extern fn(a: i32): i32 = undefined;");
    round_trips("let mut cb: &fn(a: i32): i32 = undefined;");
    round_trips("const Cb = extern fn(a: i32) callconv(.win64): i32;");
    round_trips("const Op = dyn Fn(a: i32): i32;");
    round_trips("const pick = fn(): fn(n: i32): i32 { return inc; };");
    round_trips("const pick = fn(): extern fn(n: i32): i32 { return inc; };");
    round_trips("_ = pick()(1);");
    round_trips("const here = fn(): i32 { return if comptime 1 else 2; };");
    round_trips("const here = fn(): i32 { return if !comptime 1 else 2; };");
    round_trips("const f = fn(): void { if !comptime { g(); } else if comptime { h(); } };");
    round_trips("const f = fn(): void { if (x) { g(); } else if !comptime { h(); } };");
    round_trips("const f = fn(a: i32, b: i32): i32 { return if comptime (a < b) a else b; };");
    round_trips("let mut cb: ^dyn Fn(): void = undefined;");
    round_trips("let mut w: &dyn Fn(Out = i32) = undefined;");
    round_trips("pub const min = fn(a: auto, b: auto): auto { return if (a < b) a else b; };");
    round_trips("const T = i32; pub const a = ^^i32;");
    round_trips("let mut a: std.ArrayList(u8) = undefined; let mut a: List(i32) = undefined; let "
                "mut a: []i32 "
                "= undefined;");
    round_trips("extern const foo: fn(): i32;");
    round_trips(R"(extern("kernel32") const bar: fn(): void;)");
    round_trips(R"(extern("c", "__errno_location") const errno_loc: fn(): ^mut i32;)");
    round_trips(R"(export("ghoti_add") const add = fn(a: i32, b: i32): i32 { return a + b; };)");
    round_trips("threadlocal let mut tls_counter: i32 = 0;");
    round_trips("pub threadlocal let mut tls_state: i64 = 0i64;");
    round_trips("weak extern const maybe: fn(): void;");
    round_trips("pub weak const overridable = fn(): i32 { return 1; };");
    round_trips("@[discardable] extern const puts: fn(s: ^u8): i32;");
    round_trips("@[discardable] pub const log = fn(msg: i32): i32 { return msg; };");
    round_trips("@[naked] pub const stub = fn(): void {};");
    round_trips("pub const stub = @[naked] fn(): void {};");
    round_trips("pub const handler = fn() callconv(.win64): void {};");
    round_trips("const cb = fn(x: i32) callconv(.stdcall): i32 { return x; };");
}

TEST_CASE("formatter round trip: attribute lists") {
    round_trips("@[discardable(true)] const log = fn(msg: i32): i32 { return msg; };");
    round_trips("const log = @[discardable] fn(msg: i32): i32 { return msg; };");
    round_trips("@[discardable,]\nconst log = fn(msg: i32): i32 { return msg; };");

    // A trailing comma forces the list onto its own line, even when the declaration fits.
    CHECK(format_source("@[discardable,] const log = fn(msg: i32): i32 { return msg; };") ==
          "@[discardable,]\nconst log = fn(msg: i32): i32 {\n    return msg;\n};\n");
    // Without one, a list written on its own line is pulled beside a head that fits.
    CHECK(format_source("@[discardable]\nconst log = fn(msg: i32): i32 { return msg; };") ==
          "@[discardable] const log = fn(msg: i32): i32 {\n    return msg;\n};\n");
    round_trips("const S = struct { @[align(8)] a: u8, @[align(4)] pub b: u8 };");
    round_trips("const U = union(enum) { @[align(16)] a: i32, b: u8 };");
    round_trips("@[align(64)] let mut buffer: [4]u8 = undefined;");
    round_trips("const I = interface { @[discardable] pub const close = fn(&self): i32; };");
    round_trips("@[deprecated(\"use y\")] const x = 1;");
    round_trips("const S = struct { @[deprecated] a: u8, b: u8 };");
    // A doc comment stays above the list.
    round_trips("/// Logs.\n@[discardable] const log = fn(msg: i32): i32 { return msg; };");
}

TEST_CASE("formatter round trip: raw identifiers") {
    round_trips(R"(const @"type": i32 = 0;)");
    round_trips(R"(pub const @"match" = 1;)");
    round_trips(R"(const x = @"struct".field;)");
    round_trips(R"(const f = fn(@"fn": i32, @"i32": i32): i32 { return @"fn" + @"i32"; };)");
    round_trips(R"(const @"union" = i32;)");
    round_trips(R"(const s = extern struct { @"struct": i32, @"enum": u8 };)");
    // A `pub` member's name is quoted too
    round_trips(R"(const s = struct { pub @"type": type, pub @"fn": i32 = 0 };)");
    round_trips(R"(const I = interface { pub const @"type" = fn(&self): i32; };)");
    // `and` and `or` lex as operators, so they need the raw form as names too
    round_trips(R"(const Op = enum { add, @"and", @"or" };)");
    round_trips(R"(const x = @"and" + @"or";)");
    // A name needing no escaping must format bare, even when written raw in the source.
    CHECK(format_source(R"(const @"plain" = 0;)") == "const plain = 0;\n");
    // A keyword collision round-trips through the raw form.
    CHECK(format_source(R"(const @"type" = 0;)") == "const @\"type\" = 0;\n");
}

TEST_CASE("formatter round trip: under-aligned pointers and slices") {
    round_trips(
        "const f = fn(p: ^align(1) u32, q: ^align(2) mut u16, s: []align(1) mut u32): void {};");
    round_trips("const T = []align(1) u32;");
    round_trips("const T = [:0]align(2) mut u16;");
    round_trips("const n = @sizeOf([]align(4) u8);");
}

TEST_CASE("formatter round trip: aggregates") {
    round_trips(
        "struct { let mut a: Foo = bar; const b = fn(^mut this, a: A, b: ^B): C { c; }; };");
    round_trips("union(enum) { a: i32, b: &mut T, };");
    round_trips("enum : u64 { A = 1u64, B = T, C, };");
    round_trips("enum : i64 { A = 2i64, const b = fn(&self, a: A): C { c; }; };");
    round_trips(
        "union(enum) { a: struct { b: Foo = bar, pub c: i32, let mut d: u32 = undefined; }, "
        "const b = fn(&self, a: A): C { c; }; };");
    round_trips(R"(const S = struct {
    x: i32,
    const make = fn(v: auto): i32 {
        let r: @This() = S{ .x = v };
        return r.x;
    };
};)");
}

TEST_CASE("formatter prints an interface's requirements") {
    CHECK(format_source("const C = interface:A+B{pub const c=fn(&self):i32;};") ==
          "const C = interface : A + B { pub const c = fn(&self): i32; };\n");
    CHECK(format_source("const E = interface : std.cmp.Eq {};") ==
          "const E = interface : std.cmp.Eq {};\n");
    round_trips("const C = interface : A + B { pub const c = fn(&self): i32; };");
}

TEST_CASE("formatter prints derive attributes") {
    round_trips("@[derive(std.cmp.Comparable, std.hash.Hashable)] const P = struct { x: i32 };");
}

TEST_CASE("formatter prints where clauses on functions and impls") {
    CHECK(format_source(
              "const f = fn(comptime T: type, x: T): T where T:A+B,(true) { return x; };") ==
          "const f = fn(comptime T: type, x: T): T where T: A + B, (true) {\n"
          "    return x;\n"
          "};\n");
    round_trips("const g = fn(x: auto): i32 where @TypeOf(x): Eq |y| { return y; };");
    round_trips("impl(T: type) Eq for Box(T) where T: Eq {}");
    round_trips("const I = interface {\n"
                "    pub const go = fn<'a>(&'a self, f: auto): void where @TypeOf(f): 'a;\n"
                "};");
    round_trips("impl(Ts: type...) Eq for Many(Ts...) where Ts...: Eq {}");
    round_trips("impl(Ts: type...) Eq for Many(u8, Ts...) where Ts...: Eq + Hash, (Ts.len < 4) {}");
    CHECK(format_source("const long_function_name = fn(comptime T: type, comptime U: type): T "
                        "where T: SomeLongInterface + AnotherInterface, U: YetAnotherInterface { "
                        "return 0; };") ==
          R"(const long_function_name = fn(
    comptime T: type,
    comptime U: type,
): T where T: SomeLongInterface + AnotherInterface, U: YetAnotherInterface {
    return 0;
};
)");
}

TEST_CASE("formatter keeps small interfaces inline and breaks ones with bodies") {
    CHECK(format_source("const M = interface {};") == "const M = interface {};\n");
    CHECK(format_source("const W = interface { pub const write = fn(&mut self, b: []u8): R; };") ==
          "const W = interface { pub const write = fn(&mut self, b: []u8): R; };\n");

    CHECK(format_source(
              "const W = interface { Error: type; const cap: usize = 4096; "
              "pub const write = fn(&mut self, b: []u8): R; "
              "const dbg = fn(&self): []u8; "
              "pub const writeAll = fn(&mut self, b: []u8): R { return self.write(b); }; };") ==
          R"(const W = interface {
    Error: type;

    const cap: usize = 4096;

    pub const write = fn(&mut self, b: []u8): R;
    const dbg = fn(&self): []u8;
    pub const writeAll = fn(&mut self, b: []u8): R {
        return self.write(b);
    };
};
)");
}

TEST_CASE("formatter preserves comments and groups members inside an interface") {
    constexpr std::string_view source{R"(const Reader = interface {
    // the associated error type
    Error: type;
    Width: type = usize; // an optional width

    // the buffer size to use
    const buf_size: usize;
    const max_retries: i32 = 3; // retry ceiling

    // read fills `dst`
    pub const read = fn(&self, dst: []mut u8): usize;
    const close = fn(&self): void; // release resources
};
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps a doc comment on an interface method that follows a default body") {
    constexpr std::string_view source{R"(const Reader = interface {
    /// reads one chunk
    pub const read = fn(&mut self, buf: []mut u8): usize;

    /// drains the whole source
    pub const readAll = fn(&mut self, buf: []mut u8): usize {
        let mut i: usize = 0;
        if (i == buf.len) { // done
            return i;
        }
        return i;
    };
};
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter groups interface members even with no comments") {
    CHECK(format_source("const I = interface { A: type; const n: usize; "
                        "pub const f = fn(&self): void; };") ==
          R"(const I = interface {
    A: type;

    const n: usize;

    pub const f = fn(&self): void;
};
)");

    CHECK(format_source("const M = interface { pub const a = fn(&self): void; "
                        "pub const b = fn(&self): void; };") ==
          "const M = interface { pub const a = fn(&self): void; "
          "pub const b = fn(&self): void; };\n");
}

TEST_CASE("formatter round trips impl blocks with no trailing semicolon") {
    CHECK(
        format_source(
            "impl File { pub const fromRaw = fn(fd: i32): @This() { return .{ .fd = fd }; }; }") ==
        R"(impl File {
    pub const fromRaw = fn(fd: i32): @This() {
        return .{ .fd = fd };
    };
}
)");

    CHECK(format_source("impl Writer for File { pub const write = fn(&mut self, b: []u8): R "
                        "{ return os.write(self.fd, b); }; }") ==
          R"(impl Writer for File {
    pub const write = fn(&mut self, b: []u8): R {
        return os.write(self.fd, b);
    };
}
)");

    CHECK(format_source("impl(H: type) Writer(H) { pub const fromRaw = fn(raw: H): @This() "
                        "{ return .{ .handle = raw }; }; }") ==
          R"(impl(H: type) Writer(H) {
    pub const fromRaw = fn(raw: H): @This() {
        return .{ .handle = raw };
    };
}
)");
}

TEST_CASE("formatter preserves comments inside an impl block") {
    constexpr std::string_view source{R"(impl Writer for File {
    // write pushes the whole buffer
    pub const write = fn(&mut self, b: []u8): R {
        return os.write(self.fd, b); // the syscall
    };
    // close releases the handle
    const close = fn(&self): void {};
}
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter puts a blank line between consecutive impl methods") {
    CHECK(format_source("impl A for B { pub const f = fn(&self): void {}; "
                        "pub const g = fn(&self): void {}; }") ==
          R"(impl A for B {
    pub const f = fn(&self): void {};

    pub const g = fn(&self): void {};
}
)");
}

TEST_CASE("formatter puts a blank line between a struct field and its first method, and "
          "between consecutive methods") {
    CHECK(format_source("const S = struct { x: i32, pub const get = fn(&self): i32 "
                        "{ return self.x; }; pub const inc = fn(&mut self): void "
                        "{ self.x = self.x + 1; }; };") ==
          R"(const S = struct {
    x: i32,

    pub const get = fn(&self): i32 {
        return self.x;
    };

    pub const inc = fn(&mut self): void {
        self.x = self.x + 1;
    };
};
)");
}

TEST_CASE("formatter puts a blank line between an impl block and adjacent items") {
    CHECK(format_source("impl A for B { pub const f = fn(&self): void {}; }\nconst x = 1;") ==
          R"(impl A for B {
    pub const f = fn(&self): void {};
}

const x = 1;
)");
}

TEST_CASE("formatter round trip: interfaces and impls") {
    round_trips("const M = interface {};");
    round_trips("const W = interface { Item: type = u8; const n: usize; "
                "pub const next = fn(&mut self): Item; "
                "const seal = fn(&self): void; "
                "pub const drain = fn(&mut self): void { self.seal(); }; };");
    round_trips("const X = interface { pub const f = fn(^self): i32; };");
    round_trips("impl File { pub const make = fn(): @This() { return .{}; }; }");
    round_trips("impl Writer for File { pub const write = fn(&mut self, b: []u8): R { c; }; }");
    round_trips("impl(T: type) Debug for Box(T) { pub const fmt = fn(&self): void {}; }");
    round_trips("impl(H: type, comptime n: usize) Buf(H) { const cap = n; }");
}

TEST_CASE("formatter round trip: async generators") {
    round_trips("const items = async gen fn(n: i32): i32 { yield n; };");
    round_trips("const S = interface { pub const items = async gen fn(&mut self): i32; };");
}

TEST_CASE("formatter round trip: a for loop over a stream") {
    round_trips(
        "const f = async fn(): void {\n    for (items()) |x| .await {\n        use(x);\n    }\n};");
    round_trips("const f = async fn(): void {\n    for (a, b, 0..) |x, y, i| .await {\n        "
                "use(x, y, i);\n    }\n};");
}

TEST_CASE("formatter round trip: @cfg groups inside aggregate bodies") {
    round_trips("const S = struct { dev: u64, @cfg(os == .linux) { uid: u32, gid: u32 } "
                "mode: u32, };");
    round_trips("const S = struct { a: i32, @cfg(ptr_bits >= 32) wide: i64, b: i32, };");
    round_trips("const S = struct { a: i32, @cfg(os == .linux) { l: u8 } "
                "else @cfg(os == .macos) { m: u8 } else { o: u8 } z: i32, };");
    round_trips("const U = union(enum) { @cfg(ptr_bits == 64) { a: u64 } else { a: u32 } };");
    round_trips("const E = enum { A, @cfg(os == .windows) { B, C } @cfg(os == .linux) D, F, };");
}

TEST_CASE("formatter round trip: @cfg groups gating aggregate members") {
    round_trips("const S = struct { a: i32, const k = 1; "
                "@cfg(os == .linux) { const l = fn(): i32 { return 1; }; } };");
    round_trips("const S = struct { a: i32, @cfg(ptr_bits == 64) { const W = u64; } "
                "else { const W = u32; } };");
    round_trips("const E = enum { A, @cfg(os == .linux) { const tag = 1; } "
                "else { const tag = 2; } };");
}

TEST_CASE("formatter round trip: control flow") {
    round_trips("if (a) { b; } else { c; };");
    round_trips("if comptime (a) { b; };");
    round_trips("while (true) : (i += 1) { a; } else return b;");
    round_trips("unroll while (a) { b; };");
    round_trips("do { a; } while (true);");
    round_trips("unroll do { a; } while (true);");
    round_trips("for (arr, l, p) |i, &mut j, _| { a; } else return b;");
    round_trips("unroll for (arr, 0..) |v, i| { b; };");
    round_trips("loop { a; };");
    round_trips("unroll loop { a; };");
    round_trips("const f = fn(): void { comptime unroll for (arr) |v| { b; }; };");
    round_trips("match (a) { b |c| => d, e => f, g => h, _ => d, };");
    round_trips("match (n) { 1..10 |v| => v, 10..=20 => 2, _ => 0 };");
    round_trips("match (n) { 1 |v|, 2 |v|, 5..9 |v| => v, _ => 0 };");
    round_trips("match comptime (T) { i32 => 1, i64 => 2, _ => 0 };");
    round_trips("match comptime (n) { 1 |v|, 2 |v| => v, _ => 0 };");
    round_trips("a: { continue :a; };");
    round_trips(R"(test "dump" { import other; @expect(a == true); })");
    round_trips(R"(test Allocator.free "releases the terminator" { @expect(true); })");
    round_trips(R"(test free { @expect(true); })");
    round_trips(R"(const S = struct {
    v: i32,
    const get = fn(self): i32 { return self.v; };

    test get "reads the field" {
        @expect(true);
    }

    const other = 1;
};)");
    round_trips(R"(const E = enum { a, b, test "inside an enum" { @expect(true); } };)");
    round_trips("const f = fn(): void { i++; ++i; i--; --j; a[i++] = - -x; b = c ++ d; };");
    CHECK(format_source("const v = - -x;") == "const v = - -x;\n");
}

TEST_CASE("formatter round trip: parameter packs") {
    round_trips("const f = fn(a: i32, rest...): void {};");
    round_trips("const f = fn(rest...): void {};");
    round_trips("const f = fn(rest: impl Format...): void {};");
    round_trips("const f = fn(rest: impl (A + B)...): void {};");
    round_trips("const use = fn(): void { log(a, rest...); };");
    round_trips("const use = fn(): void { dump(a, rest..., b); };");
}

TEST_CASE("formatter round trip: `auto` patterns and `impl Fn`") {
    round_trips("const f = fn(a: &mut auto, b: []auto, c: [3]auto, d: ^^auto): void {};");
    round_trips("const f = fn(g: impl Fn(n: i32): auto, h: &impl Fn(x: []auto): bool): void {};");
    round_trips("const f = fn(xs: []impl Area): void {};");
}

TEST_CASE("formatter round trip: nested module") {
    round_trips(R"(pub const main = fn(): i32 {
    let mut u = U{ .b = 7 };
    for (0..3) |v| { sum = sum + v; }
    return match (u) { .a => 1, .b => 2, };
};)");
}

TEST_CASE("formatter round trip: adjacent brace-tailed statements keep their terminators") {
    round_trips(".{ .a = 3 }; TT{ .adfasf = a }; .{};");
    round_trips("[1uz]A{a}; [_]i32{}; b.c;");
    round_trips("if (a) { b; }; .c;");
    round_trips("match (a) { _ => d, }; x[0];");
    round_trips("struct { a: i32 }; .field;");
}

TEST_CASE("formatter preserves leading, trailing, and in-block comments") {
    constexpr std::string_view source{R"(// File leading comment
const X = 1;
// leading comment
pub const main = fn(): i32 { // trailing on brace
    // comment before decl
    let mut sum: i32 = 0; // trailing
    // comment between statements
    if (sum == 0) { // comment in if header context
        sum = sum + 1;
        // comment before closing brace
    }
    for (0..3) |v| { // comment in for header
        sum = sum + v;
    }
    match (sum) {
        // comment inside match
        4 => {
            sum = sum + 100;
        },
        _ => {},
    }
    return sum;
    // trailing comment before closing brace
};
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter preserves comments inside aggregates") {
    constexpr std::string_view source{R"(const S = struct {
    // comment before field
    x: i32, // field trailing

    // comment before member
    const m = fn(): i32 {
        return x;
    };
};
)"};

    CHECK(format_source(source) == source);

    constexpr std::string_view union_source{R"(const U = union(enum) {
    a: i32, // comment
    b: u8,
};
)"};
    round_trips(union_source);

    constexpr std::string_view union_no_trailing_comma{R"(const U = union(enum) {
    a: i32, // comment
    b: u8
};
)"};
    CHECK(format_source(union_no_trailing_comma) == union_source);
}

TEST_CASE("formatter keeps comments on the items of an array literal") {
    round_trips(R"(test "x" {
    const cases = [_][4]i32{
        [_]i32{ 0, 1, 0, 0 },
        [_]i32{ -2, 1, -2, 0 }, //afasdf
        [_]i32{ -2, -1, 2, 0 },
    };
}
)");

    round_trips(R"(const table = [_]u8{
    // leading
    1, // one

    // after a blank line
    2,
    // dangling before the brace
};
)");

    // The comment forces the break, and the last item gets its comma
    CHECK(format_source("const a = [_]u8{ 1, // one\n 2 };\n") ==
          "const a = [_]u8{\n    1, // one\n    2,\n};\n");
}

TEST_CASE("formatter keeps comments on call arguments, initializers, and parameters") {
    round_trips(R"(test "x" {
    foo(
        a, // first
        // before b
        b,
    );
    @call(
        .always_inline, // modifier
        f,
        x,
    );
    let p = .{
        .x = 1, // x
        .y = 2,
    };
    const f = fn(
        a: i32, // a
        // before b
        b: i32,
    ): void {};
}
)");

    round_trips(R"(extern("kernel32", "Foo") const Foo: extern fn(
    code_page: u32, // CP_*
    flags: u32,
) callconv(.winapi): i32;
)");

    round_trips(R"(const v = @cfgValue(
    os == .windows => 1, // win
    _ => 2,
);
)");

    // A comment after the closing delimiter stays on the statement
    round_trips("const a = foo(1, 2); // after\n");
}

TEST_CASE("formatter keeps a comment that follows an operator") {
    round_trips(R"(test "x" {
    let c = 1 + // plus
        2;
    x = // assign
        3;
    const y: i32 = // decl
        4;
    let p = .{
        .a = // field
            5,
    };
}
)");
}

TEST_CASE("formatter separates an enum declaration from what follows like other aggregates") {
    CHECK(format_source("const E = enum { a, b };\nconst z = 1;\n") ==
          "const E = enum { a, b };\n\nconst z = 1;\n");
}

TEST_CASE("formatter drops a CRLF line's carriage return from comments") {
    CHECK(format_source(
              "const x = 1; // hi\r\n// own line\r\nconst y = [_]u8{\r\n    1, // one\r\n    "
              "2,\r\n};\r\n") ==
          "const x = 1; // hi\n// own line\nconst y = [_]u8{\n    1, // one\n    2,\n};\n");
}

TEST_CASE("formatter preserves standalone comments") {
    CHECK(format_source("// single line comment\n") == "// single line comment\n");
    CHECK(format_source("// comment 1\n// comment 2\n") == "// comment 1\n// comment 2\n");
}

TEST_CASE("formatter preserves `///` doc comments and `//!` module docs") {
    constexpr std::string_view source{R"(//! Module-level documentation.
//! Second line.

/// Documents the constant.
const a = 1;

const S = struct {
    /// Documents the field.
    x: i32,
};

const b = 2; /// trailing doc
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter does not insert extra newlines after trailing comments") {
    constexpr std::string_view source{R"(const a = 1; // comment a
const b = 2; // comment b
const c = 3; // comment c
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter preserves trailing comments on statements without extra blank lines") {
    constexpr std::string_view source{R"(pub const foo = fn(): void {
    let mut x = 1; // comment on x
    let mut y = 2; // comment on y
    let mut z = 3;
    // comment on z
};
)"};

    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps the blank line before a leading comment group") {
    constexpr std::string_view top_level{R"(const a: i32 = 2;

// some comment
const b: i32 = 3;
)"};
    CHECK(format_source(top_level) == top_level);

    constexpr std::string_view in_block{R"(const f = fn(): void {
    let mut a = 1;

    // some comment
    let mut b = 2;
};
)"};
    CHECK(format_source(in_block) == in_block);

    constexpr std::string_view two_comments{R"(const a: i32 = 2;

// first

// second
const b: i32 = 3;
)"};
    CHECK(format_source(two_comments) == two_comments);

    constexpr std::string_view no_blank{R"(const a: i32 = 2;
// some comment
const b: i32 = 3;
)"};
    CHECK(format_source(no_blank) == no_blank);

    CHECK(format_source("// file header\nconst a = 1;\n") == "// file header\nconst a = 1;\n");
}

TEST_CASE("formatter preserves discarded function parameters") {
    CHECK(format_source("const f = fn(_: i32): void {};\n") == "const f = fn(_: i32): void {};\n");
    CHECK(format_source("const f = fn(a: i32, _: bool, _: []u8): void {};\n") ==
          "const f = fn(a: i32, _: bool, _: []u8): void {};\n");
}

TEST_CASE("formatter formats errdefer statements") {
    CHECK(format_source("const f = fn(): void { errdefer a(); };\n") ==
          "const f = fn(): void {\n    errdefer a();\n};\n");
    CHECK(format_source("const f = fn(): void { errdefer |e| cleanup(e); };\n") ==
          "const f = fn(): void {\n    errdefer |e| cleanup(e);\n};\n");
    CHECK(format_source("const f = fn(): void { errdefer |_| cleanup(); };\n") ==
          "const f = fn(): void {\n    errdefer |_| cleanup();\n};\n");
    CHECK(format_source("const f = fn(): void { errdefer |&e| cleanup(e); };\n") ==
          "const f = fn(): void {\n    errdefer |&e| cleanup(e);\n};\n");
    CHECK(format_source("const f = fn(): void { errdefer |^e| cleanup(e); };\n") ==
          "const f = fn(): void {\n    errdefer |^e| cleanup(e);\n};\n");
    round_trips("const f = fn(): void {\n    errdefer |e| cleanup(e);\n};\n");
    round_trips("const f = fn(): void {\n    errdefer |mut e| cleanup(e);\n};\n");
    round_trips("const f = fn(): void {\n    errdefer |.{ .code = |c|, .line = |&l| }| "
                "cleanup(c, l);\n};\n");
    round_trips("const f = fn(): void {\n    errdefer |.{ |a|, _ }| cleanup(a);\n};\n");
}

TEST_CASE("formatter round-trips multiline string literals") {
    // After `=` the string starts its own line, so every line of it aligns
    CHECK(format_source("const a = \\\\Hello\n\\\\World\n;\n") ==
          "const a =\n    \\\\Hello\n    \\\\World\n;\n");
    CHECK(format_source("const a = \\\\Hello, World!\n;\n") ==
          "const a =\n    \\\\Hello, World!\n;\n");
    round_trips("const a = \\\\First line\n    \\\\Second line\n    \\\\    still indented\n;\n");
}

TEST_CASE("formatter leaves no lone trailing comma after a multiline string") {
    CHECK(format_source("const f = fn(): void { g(\n\\\\a\n\\\\b\n,); };\n") ==
          "const f = fn(): void {\n    g(\n        \\\\a\n        \\\\b\n    );\n};\n");
    CHECK(format_source("const x: S = .{ .n = 1, .s =\n\\\\tail\n};\n") ==
          "const x: S = .{\n    .n = 1,\n    .s =\n        \\\\tail\n};\n");
    // Before the last item, the separator comma has to start the next line
    CHECK(format_source("const f = fn(): void { g(\n\\\\a\n, 2); };\n") ==
          "const f = fn(): void {\n    g(\n        \\\\a\n        ,\n        2,\n    );\n};\n");
    round_trips("const f = fn(): void { g(\n\\\\a\n\\\\b\n); };\n");
}

TEST_CASE("formatter puts a multiline asm template on lines of its own") {
    constexpr std::string_view formatted{"const f = fn(): void {\n"
                                         "    asm {\n"
                                         "        template:\n"
                                         "            \\\\mov %1, %0\n"
                                         "            \\\\add %2, %0\n"
                                         "        ,\n"
                                         "        options: (volatile),\n"
                                         "    };\n"
                                         "};\n"};
    CHECK(format_source("const f = fn(): void { asm { template: \\\\mov %1, %0\n"
                        "\\\\add %2, %0\n, options: (volatile) }; };\n") == formatted);
    round_trips(formatted);
}

TEST_CASE("formatter keeps top-level statements between fmt off and on as written") {
    CHECK(format_source("const  a=1;\n"
                        "// ghoti fmt: off\n"
                        "const  b   = 2;\n"
                        "const c=[3]i32{ 1,2,   3 };\n"
                        "// ghoti fmt: on\n"
                        "const  d=4;\n") == "const a = 1;\n"
                                            "// ghoti fmt: off\n"
                                            "const  b   = 2;\n"
                                            "const c=[3]i32{ 1,2,   3 };\n"
                                            "// ghoti fmt: on\n"
                                            "const d = 4;\n");

    // Author blank lines around the region survive, and none appear where there were none
    constexpr std::string_view spaced{"const a = 1;\n"
                                      "\n"
                                      "// ghoti fmt: off\n"
                                      "const  b = 2;\n"
                                      "// ghoti fmt: on\n"
                                      "\n"
                                      "const d = 4;\n"};
    CHECK(format_source(spaced) == spaced);
    CHECK(format_source("const a = 1;\n// ghoti fmt: off\nconst  b = 2;\n// ghoti fmt: on\nconst "
                        "d = 4;\n") ==
          "const a = 1;\n// ghoti fmt: off\nconst  b = 2;\n// ghoti fmt: on\nconst d = 4;\n");
    round_trips(spaced);
}

TEST_CASE("formatter keeps everything after an unclosed fmt off as written") {
    constexpr std::string_view src{"const a = 1;\n"
                                   "// ghoti fmt: off\n"
                                   "const  b = 2;\n"
                                   "const f = fn():void{return;};\n"};
    CHECK(format_source(src) == src);
}

TEST_CASE("formatter keeps a fmt off region inside a block, with its own indentation") {
    constexpr std::string_view src{"const f = fn(): void {\n"
                                   "  let x = 1;\n"
                                   "        // ghoti fmt: off\n"
                                   "  let m = [4]i32{\n"
                                   "      1, 0,\n"
                                   "      0, 1,\n"
                                   "  };\n"
                                   "        // ghoti fmt: on\n"
                                   "  let   y = 2;\n"
                                   "};\n"};
    CHECK(format_source(src) == "const f = fn(): void {\n"
                                "    let x = 1;\n"
                                "        // ghoti fmt: off\n"
                                "  let m = [4]i32{\n"
                                "      1, 0,\n"
                                "      0, 1,\n"
                                "  };\n"
                                "        // ghoti fmt: on\n"
                                "    let y = 2;\n"
                                "};\n");
    round_trips(src);

    // The closing marker can sit just before the closing brace
    constexpr std::string_view at_end{"const f = fn(): void {\n"
                                      "    // ghoti fmt: off\n"
                                      "    let   x = 1; // kept\n"
                                      "    // ghoti fmt: on\n"
                                      "};\n"};
    CHECK(format_source(at_end) == at_end);
}

TEST_CASE("formatter keeps aligned fields, variants and members inside fmt off") {
    constexpr std::string_view fields{"const S = struct {\n"
                                      "    a: i32,\n"
                                      "    // ghoti fmt: off\n"
                                      "    bb:   u8,\n"
                                      "    ccc:  u16,\n"
                                      "    // ghoti fmt: on\n"
                                      "    d: i32,\n"
                                      "};\n"};
    CHECK(format_source(fields) == fields);
    round_trips(fields);

    constexpr std::string_view variants{"const E = enum {\n"
                                        "    // ghoti fmt: off\n"
                                        "    a   = 1,\n"
                                        "    bcd = 22,\n"
                                        "    // ghoti fmt: on\n"
                                        "    e = 3,\n"
                                        "};\n"};
    CHECK(format_source(variants) == variants);
    round_trips(variants);

    constexpr std::string_view members{"const S = struct {\n"
                                       "    x: i32,\n"
                                       "\n"
                                       "    // ghoti fmt: off\n"
                                       "    const  A = 1;\n"
                                       "    // ghoti fmt: on\n"
                                       "    const B = 2;\n"
                                       "};\n"};
    CHECK(format_source(members) == members);
    round_trips(members);
}

TEST_CASE("formatter keeps the comments in what is matched out of the arms") {
    for (const std::string_view comment : {"// The field", "/// The field"}) {
        const auto source{fmt::format("const f = fn(): void {{\n"
                                      "    match (struct {{\n"
                                      "        {}\n"
                                      "        a: i32,\n"
                                      "    }}) {{\n"
                                      "        // The arm\n"
                                      "        0 => {{}},\n"
                                      "    }}\n"
                                      "}};\n",
                                      comment)};
        CHECK(format_source(source) == source);
    }
}

TEST_CASE("formatter keeps a comment after a construct's head out of what the head holds") {
    for (const std::string_view head : {"if (g(struct { const a = 1; })) {",
                                        "while (g(struct { const a = 1; })) {",
                                        "for (g(struct { const a = 1; })) |_| {",
                                        "match (g(struct { const a = 1; })) {"}) {
        const auto once{format_source(
            fmt::format("const f = fn(): void {{\n    {} // note\n        {}\n    }}\n}};\n",
                        head,
                        head.starts_with("match") ? "0 => {}," : "go();"))};
        CAPTURE(once);
        CHECK(once.contains("const a = 1;\n"));
        CHECK(once.contains("// note"));
        CHECK(format_source(once) == once);
    }

    constexpr std::string_view call{"const f = fn(): void {\n"
                                    "    match (g(\n"
                                    "        1, // first\n"
                                    "        // second\n"
                                    "        2,\n"
                                    "    )) {\n"
                                    "        // The arm\n"
                                    "        0 => {},\n"
                                    "    }\n"
                                    "};\n"};
    CHECK(format_source(call) == call);
}

TEST_CASE("formatter keeps the doc after a member that it breaks over lines") {
    constexpr std::string_view source{
        "const S = struct {\n"
        "    const LONGEST: Duration = .{ .nanos = max_int(u64) }; /// The longest\n"
        "};\n"};
    for (const u16 width : {u16{60}, u16{40}, u16{24}}) {
        const auto formatted{format_source(source, width)};
        CHECK(formatted.contains("; /// The longest\n"));
        helpers::stays_formatted(source, width);
    }
}

TEST_CASE("formatter leaves a comment with the last of what shares its line") {
    CHECK(format_source("const  a = 1;const  b = 2; // end\n") ==
          "const a = 1;\nconst b = 2; // end\n");
    CHECK(format_source("const f = fn(): void { g(1); g(2); // tail\n};\n") ==
          "const f = fn(): void {\n    g(1);\n    g(2); // tail\n};\n");
    CHECK(format_source("const S = struct {\n    a: i32, b: i32, // both\n    c: i32,\n};\n") ==
          "const S = struct {\n    a: i32,\n    b: i32, // both\n    c: i32,\n};\n");
    CHECK(format_source("const E = enum {\n    a, b, // both\n    c,\n};\n") ==
          "const E = enum {\n    a,\n    b, // both\n    c,\n};\n");
    // One after the closing brace is no part of what the braces hold
    for (const std::string_view closed : {"const T = struct { x: i32 }; // end\n",
                                          "const U = union(enum) { x: i32 }; // end\n",
                                          "const E = enum { a, b }; // end\n"}) {
        CHECK(format_source(closed) == closed);
    }
}

TEST_CASE("formatter keeps a region up to the bracket that closes what holds it") {
    constexpr std::string_view kept{"const S = struct {\n"
                                    "    // ghoti fmt: off\n"
                                    "    d:  fn(a:  i32): i32,\n"
                                    "};\n\n"
                                    "const T = struct { x: i32 }; // end\n"};
    CHECK(format_source("const S = struct {\n"
                        "    // ghoti fmt: off\n"
                        "    d:  fn(a:  i32): i32,  };const  T = struct {  x: i32 }; // end\n") ==
          kept);
    round_trips(kept);

    constexpr std::string_view body{"const f = fn(): i32 {\n"
                                    "    // ghoti fmt: off\n"
                                    "    return  1;\n"
                                    "};\n\n"
                                    "const a = 2;\n"};
    CHECK(format_source("const f = fn(): i32 {\n"
                        "    // ghoti fmt: off\n"
                        "    return  1; };  const  a = 2;\n") == body);
    round_trips(body);
}

TEST_CASE("formatter reads no bracket in a comment or a string of a region") {
    for (const std::string_view held : {"//}", "//)", "// ]"}) {
        const auto source{fmt::format("// ghoti fmt: off\n{}\nconst  a = 1;\n", held)};
        CHECK(format_source(source) == source);
    }
    constexpr std::string_view text{"const S = struct {\n"
                                    "    // ghoti fmt: off\n"
                                    "    const  CLOSE =\n"
                                    "        \\\\}\n"
                                    "    ;\n"
                                    "    const  B = 2;\n"
                                    "};\n"};
    CHECK(format_source(text) == text);
}

TEST_CASE("formatter treats fmt off markers that aren't on their own line as comments") {
    CHECK(format_source("const  a = 1; // ghoti fmt: off\nconst  b = 2;\n") ==
          "const a = 1; // ghoti fmt: off\nconst b = 2;\n");
    // Both markers before a statement have nothing to keep
    CHECK(format_source("// ghoti fmt: off\n// ghoti fmt: on\nconst  b = 2;\n") ==
          "// ghoti fmt: off\n// ghoti fmt: on\nconst b = 2;\n");
}

constexpr std::string_view corpus{
#include "golden.gh.inc"
};

TEST_CASE("formatter round-trips default parameter values") {
    constexpr std::string_view src{
        R"(const f = fn(a: i32, b: i32 = a * 2, comptime T: type = i32): T {
    return a + b;
};
)"};
    CHECK(format_source("const f = fn(a: i32, b: i32=a*2, comptime T: type=i32): T {\n    return "
                        "a + b;\n};\n") == src);
    CHECK(format_source(src) == src);
}

TEST_CASE("formatter round trip: full node corpus") { round_trips(corpus); }

TEST_CASE("formatter moves a value that fits on the next line after its `=`") {
    const auto source{"let y = lo + r2 * poly[0] + r * r2 * (poly[1] + r * poly[2] + r2 * "
                      "(poly[3] + r * poly[4])) + hi;\n"};
    CHECK(format_source(source, 96) ==
          "let y =\n"
          "    lo + r2 * poly[0] + r * r2 * (poly[1] + r * poly[2] + r2 * (poly[3] + r * "
          "poly[4])) + hi;\n");
}

TEST_CASE("formatter fills an operator chain and keeps a parenthesized chain on its line") {
    const auto source{"let y = r3 * (poly1[1] + r * poly1[2] + r2 * poly1[3] + r3 * (poly1[4] + "
                      "r * poly1[5] + r2 * poly1[6] + r3 * (poly1[7] + r * poly1[8] + r2 * "
                      "poly1[9] + r3 * poly1[10])));\n"};
    CHECK(format_source(source) ==
          "let y = r3 * (poly1[1] + r * poly1[2] + r2 * poly1[3] +\n"
          "    r3 * (poly1[4] + r * poly1[5] + r2 * poly1[6] +\n"
          "        r3 * (poly1[7] + r * poly1[8] + r2 * poly1[9] + r3 * poly1[10])));\n");
}

TEST_CASE("formatter indents a nested chain one level per parenthesis") {
    const auto source{"let r = s2 + z * (s3 + z * (s4 + z * (s5 + z * (s6 + z * (s7 + z * (s8 "
                      "+ z * (s9 + z * (s10 + z * (s11 + z * s12)))))))));\n"};
    CHECK(format_source(source) ==
          "let r = s2 +\n"
          "    z * (s3 +\n"
          "        z * (s4 +\n"
          "            z * (s5 +\n"
          "                z * (s6 + z * (s7 + z * (s8 + z * (s9 + z * (s10 + z * (s11 + z * "
          "s12)))))))));\n");
}

TEST_CASE("formatter moves a parenthesized chain to its own line when it fits there") {
    const auto source{"const HAS = @cfgValue(os == .macos or os == .windows or (os == .linux "
                      "and (arch == .x86_64 or arch == .aarch64)));\n"};
    CHECK(format_source(source, 80) ==
          "const HAS = @cfgValue(os == .macos or os == .windows or\n"
          "    (os == .linux and (arch == .x86_64 or arch == .aarch64)));\n");
}

TEST_CASE("formatter breaks a chain before the operand that would overflow its line") {
    CHECK(format_source("if (aaaaaaaaaaaaaa == bbbbbbbbbbbbbb and (cccccccccccc > 0 or dddd > 0)) "
                        "{}\n",
                        60) == "if (aaaaaaaaaaaaaa == bbbbbbbbbbbbbb and\n"
                               "    (cccccccccccc > 0 or dddd > 0)) {}\n");
}

TEST_CASE("formatter assigns an operator chain like a declaration") {
    CHECK(format_source("r = t_table[1] + w * (t_table[3] + w * (t_table[5] + w * (t_table[7] + "
                        "w * (t_table[9] + w * t_table[11]))));\n") ==
          "r = t_table[1] +\n"
          "    w * (t_table[3] + w * (t_table[5] + w * (t_table[7] + w * (t_table[9] + w * "
          "t_table[11]))));\n");
}

TEST_CASE("formatter breaks a chain of calls before each call (#1751)") {
    CHECK(format_source("import raylib as rl;\nconst config = rl.FLAG_WINDOW_RESIZABLE"
                        ".combine(rl.FLAG_VSYNC_HINT).combine(rl.FLAG_WINDOW_HIGHDPI);\n",
                        80) == R"(import raylib as rl;
const config = rl.FLAG_WINDOW_RESIZABLE
    .combine(rl.FLAG_VSYNC_HINT)
    .combine(rl.FLAG_WINDOW_HIGHDPI);
)");
    // Wherever one stands by itself, with what follows a call on that call's line
    CHECK(format_source("const f = fn(): i32 { return values.iter().filter(is_odd)?.map(square)[0]"
                        ".count; call(values.iter().filter(is_odd).map(square_them), 2); };\n",
                        50) == R"(const f = fn(): i32 {
    return values
        .iter()
        .filter(is_odd)?
        .map(square)[0].count;
    call(
        values
            .iter()
            .filter(is_odd)
            .map(square_them),
        2,
    );
};
)");
    // One that fits stays on its line, as does one with an argument that needs several
    round_trips("const a = values.iter().filter(is_odd).map(square);\n");
    round_trips(R"(const a = values.iter().map(fn(x: i32): i32 {
    return x * 2;
}).filter(is_odd);
)");
}

TEST_CASE("formatter lays a chain out within the width wherever it stands") {
    // A field stays with the call before it
    CHECK(format_source("const f = fn(): void { values.iter().field.map(run); };\n", 28) ==
          R"(const f = fn(): void {
    values
        .iter().field
        .map(run);
};
)");
    // The body of an `if` moves whole before its calls break, which they do there if they have to
    CHECK(format_source("const f = fn(): void { if (condition) values.iter().for_each(run); };\n",
                        44) == R"(const f = fn(): void {
    if (condition)
        values.iter().for_each(run);
};
)");
    CHECK(format_source("const f = fn(): void { if (condition) values.iter().map(square)"
                        ".for_each(run); };\n",
                        40) == R"(const f = fn(): void {
    if (condition)
        values
            .iter()
            .map(square)
            .for_each(run);
};
)");
    // What comes before a chain breaks when the chain can't make room for it
    const auto typed{format_source("let x: GenericType(a, b) = values.iter()"
                                   ".second(first_long_argument, second_long_argument);\n",
                                   40)};
    CAPTURE(typed);
    for (const auto line : typed | std::views::split('\n')) {
        CHECK(std::ranges::distance(line) <= 40);
    }
    CHECK(format_source(typed, 40) == typed);
}

TEST_CASE("formatter keeps what names a function or a type together in a chain") {
    // A module's function, a type's, and what a short name is called on
    CHECK(format_source("import std;\nconst f = fn(): void { let found = std.mem.find(haystack, "
                        "needle_that_is_long).unwrap_or(0); };\n",
                        60) == R"(import std;
const f = fn(): void {
    let found = std.mem.find(
        haystack,
        needle_that_is_long,
    ).unwrap_or(0);
};
)");
    CHECK(format_source("import std;\nconst list = std.ArrayList(u8).with_capacity(allocator, 128)"
                        ".unwrap_or_panic();\n",
                        70) == R"(import std;
const list =
    std.ArrayList(u8).with_capacity(allocator, 128).unwrap_or_panic();
)");
}

TEST_CASE("formatter keeps a comment in a chain of calls where it is") {
    round_trips(R"(const a = some_value
    .method_one() // why one
    .method_two(1)
    // on a line of its own
    .method_three();
)");
    round_trips(R"(const f = fn(): void {
    x = value // the head
        .first()
        .second();
    call(
        value.first() // inner
            .second(),
        2,
    );
    value.field // a field
        .other.first();
};
)");
}

TEST_CASE("formatter moves an if's body to its own line before splitting it (#1757)") {
    CHECK(format_source("const f = fn(): void { if (a_condition_that_is_long) target = first + "
                        "second * third_operand; if (another_condition) return call(first, "
                        "second, third); };\n",
                        60) == R"(const f = fn(): void {
    if (a_condition_that_is_long)
        target = first + second * third_operand;
    if (another_condition)
        return call(first, second, third);
};
)");
    // An assignment moves even where it has to split as well, and in an arm or an `else`
    CHECK(format_source("const f = fn(): void { if (c) target = first_operand_here + "
                        "second_operand_here + third_operand; match (x) { .a => target = "
                        "first_operand + second_operand, _ => {} } };\n",
                        52) == R"(const f = fn(): void {
    if (c)
        target = first_operand_here +
            second_operand_here + third_operand;
    match (x) {
        .a =>
            target = first_operand + second_operand,
        _ => {},
    }
};
)");
    // One that fits stays, and so does a call that breaks inside its parentheses either way
    round_trips("const f = fn(): void {\n    if (c) x = 1;\n};\n");
    round_trips(R"(const f = fn(): void {
    if (c) call(fn(): void {
        run();
    });
};
)");
}

TEST_CASE("formatter keeps a comment after an operator in a chain") {
    round_trips("const x = a + // why\n    b + c;\n");
}

TEST_CASE("A call's lone aggregate argument hugs the parentheses in one pass (#593)") {
    const std::string_view long_call{
        "const P = @Struct(.{ .fields = &.{ .{ .name = \"x\", .type = i32 }, .{ .name = \"x\", "
        ".type = i32 } }, .is_extern = false, .is_packed = false, .backing_bits = 0 });\n"};
    const auto once{helpers::format_source(long_call)};
    CHECK(once == R"(const P = @Struct(.{
    .fields = &.{ .{ .name = "x", .type = i32 }, .{ .name = "x", .type = i32 } },
    .is_extern = false,
    .is_packed = false,
    .backing_bits = 0,
});
)");
    CHECK(helpers::format_source(once) == once);

    // One that fits stays on its line, and a written trailing comma keeps its own line
    round_trips("const x = f(.{ .a = 1 });");
    CHECK(helpers::format_source("const x = f(.{ .a = 1 },);\n") ==
          "const x = f(\n    .{ .a = 1 },\n);\n");
}

TEST_CASE("Formatting keeps the meaning of the fuzzer's first smoke-round cases") {
    // A destructuring `else` that is a statement ends in its own `;`
    round_trips("const f = fn(x: i32): void {\n    let .some = x else return;\n};");
    // A `comptime` pack keeps its `comptime`
    round_trips("const f = fn(comptime xs...): comptime_int;");
    // A raw name spelled like a C type stays raw
    round_trips("const f = fn(): void {\n    _ = @\"c_int\";\n};");
}

TEST_CASE("A raw name under a pointer or reference type keeps its quotes (#619)") {
    round_trips("const f = fn(p: ^@\"a b\"): i32 {\n    return 0;\n};");
    round_trips(R"(const f = fn(p: &@"x y", q: ^mut @"z w"): void {};)");
    round_trips("let p: ^@\"i32\" = undefined;");
    round_trips("let p: ^mut i32 = undefined;");
    round_trips("let x: @TypeOf = 1;");
    round_trips("let p: ^@TypeOf = undefined;");
}

TEST_CASE("An operator after a broken operand follows its closing bracket in one pass (#621)") {
    const auto once{helpers::format_source(
        "const f = fn(): u128 {\n    return apply(&c, [_]u128{0x00000000800000000000000180000000, "
        "0x000000008000000000000000FFFFFFFF, 0x00000000000000000000000000000001}) + apply(&f, "
        "2);\n};\n")};
    CHECK(once.contains("    return apply(&c, [_]u128{\n"));
    CHECK(once.contains("    }) + apply(&f, 2);\n"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A lone bracketed argument hugs alike whether the source broke it or not (#621)") {
    const std::string_view flat{"const t = fn(): void {\n    @expect(std.mem.eql(u8, "
                                "\"340282366920938463463374607431768211455-9223372036854775809\", "
                                "backing[..stream.pos]));\n};\n"};
    const auto             once{helpers::format_source(flat)};
    CHECK(once == R"(const t = fn(): void {
    @expect(std.mem.eql(
        u8,
        "340282366920938463463374607431768211455-9223372036854775809",
        backing[..stream.pos],
    ));
};
)");
    CHECK(helpers::format_source(once) == once);

    // A head too long to hug puts the argument on a line of its own
    const auto long_head{helpers::format_source(
        "const t = check_that_this_function_name_is_long(another_function_with_a_long_name_x("
        "argument_one, argument_two));\n",
        60)};
    CHECK(long_head.starts_with("const t = check_that_this_function_name_is_long(\n"));
    CHECK(helpers::format_source(long_head, 60) == long_head);
}

TEST_CASE("A group stays flat when a later list on its line breaks either way (#623)") {
    const auto typed{helpers::format_source(
        "const f = fn(): void { let mut buffered: BufferedWriter(std.io.FixedBufferStream) = .{ "
        ".inner = std.io.FixedBufferStream.init(&storage), .end = 0, .capacity = storage.len * 2 "
        "}; };\n")};
    CHECK(typed.contains("    let mut buffered: BufferedWriter(std.io.FixedBufferStream) = .{\n"));
    CHECK(helpers::format_source(typed) == typed);

    const auto head{helpers::format_source("const f = fn(): i32 { if (i > limit) return g(i32, "
                                           "first_over(170141183460469231731687303715884105727u8) "
                                           "+ first_over(1000u32)) - 1000; };\n")};
    CHECK(head.contains("    if (i > limit) return g(\n"));
    CHECK(helpers::format_source(head) == head);

    // A later group that fits once the earlier one breaks still makes it break
    const auto signature{helpers::format_source(
        "pub const open = fn(path: [:0]u8, access: u32, share: u32, disposition: u32, flags: u32): "
        "R(Handle) {\n    return;\n};\n")};
    CHECK(signature.contains("\n): R(Handle) {\n"));
}

TEST_CASE("A value moves under its `=` before a call in the type breaks (#669)") {
    const auto once{helpers::format_source(
        "pub const f = fn(): void { { let expected_order: stdOption(Order) = if (expected_unord) "
        ".empty else match (std0) { 0 => 0 }; } };\n")};
    CHECK(once.contains("        let expected_order: stdOption(Order) =\n"
                        "            if (expected_unord) .empty else match (std0) { 0 => 0 };\n"));
    CHECK(helpers::format_source(once) == once);

    // An attribute takes its own line instead, and a lone name never moves
    const auto attributed{helpers::format_source(
        "const f = fn(): void { @[align(@alignOf(Dst))] let result: DstRep = abs_result | "
        "@truncate(DstRep, sign >> @intCast(src_bits - dst_bits)); };\n")};
    CHECK(attributed.contains("    @[align(@alignOf(Dst))]\n    let result: DstRep = abs_result"));
    CHECK(helpers::format_source(attributed) == attributed);
    const auto stepped{helpers::format_source(
        "const f = fn(): void { if comptime (has_chunks) { while (i + chunk_size <= n and "
        "!bytes_differ(chunk_size, a + i, b + i)) : (i += chunk_size) {} } };\n")};
    CHECK(stepped.contains(": (i += chunk_size) {}"));
    CHECK(helpers::format_source(stepped) == stepped);
}

TEST_CASE("A list that can never fit is measured broken by what comes before it (#677)") {
    const auto once{helpers::format_source(
        "const f = fn(): i32 {\n    if (@byteSwap() != 0x100f0e0d0c0b0a090807060504030201) if "
        "(@byteSwap(floor_f32(-1.3) == "
        "-[_]u128{x0000000180000000FFFFFFFF00000001x00000000000000000000000000000000x00000000800000"
        "0000000000FFFFFFFF}) ) {  }\n};\n")};
    CHECK(once.contains("    if (@byteSwap() != 0x100f0e0d0c0b0a090807060504030201) if "));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A list holding a block doesn't break the call before it (#684)") {
    const auto once{helpers::format_source(
        "pub const test_fn = fn():([_]@TypeOf(0){ undefined, fn():([_]0(undefined){ undefined, "
        "undefined }) {\n                0;\n            } }) ;\n")};
    CHECK(once.contains("pub const test_fn = fn(): ([_]@TypeOf(0){\n"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("An if's statement body keeps its `;` outside a statement (#691)") {
    CHECK(helpers::format_source("const F = fn(v: if (0) break;): T;\n") ==
          "const F = fn(v: if (0) break;): T;\n");
    CHECK(helpers::format_source("const F = fn(v: if (0) return; else continue;): T;\n") ==
          "const F = fn(v: if (0) return; else continue;): T;\n");

    // A statement still writes the one `;` after the body that ends it
    constexpr std::string_view statements{"const f = fn(): void {\n"
                                          "    while (true) {\n"
                                          "        if (x) break;\n"
                                          "        if (y) return;\n"
                                          "    }\n"
                                          "};\n"};
    CHECK(helpers::format_source(statements) == statements);
}

TEST_CASE("fmt settles a list's added trailing comma in one run (#711)") {
    const auto once{helpers::format_source(
        "fn(): 0() {\n    if (0 or 0 != .unsigned)\n    @compileError(&\"log2_int requires an "
        "unsigned integer, and it was given one of type \" ++ @typeName(0));\n}\n")};
    CHECK(once.contains("    if (0 or 0 != .unsigned) @compileError(\n"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A group stays flat only when its own lists do, so their commas don't change it") {
    // A comparison that keeps its operator on the line keeps its call flat too
    const auto compared{helpers::format_source(
        "pub const main = fn(): i32 {\n    if (@tan(big) != @tan(@bitCast(f32, 0x61ac20b0u32)))\n"
        "    if (@cos(@\"👨‍👩‍👧\") != @cos(@as(f80, 0.75)) or comptime @log((two)) != "
        "@log(@as(f128, 3.0))) { return 7; }\n    return 0;\n};\n")};
    CHECK(helpers::format_source(compared) == compared);

    // An operator stays on its line when the call after it breaks either way
    const auto chained{helpers::format_source(
        "const f = fn(comptime T: type): void {\n    if comptime (fn(): i32 {\n        return "
        "0;\n    } or info.int.signedness != .unsigned) @compileError(\"log2_int requires an "
        "unsigned integer, got \" + main = fn(): i32 + @typeName(T));\n};\n")};
    CHECK(chained.contains("    } or info.int.signedness != .unsigned) @compileError(\n"));
    CHECK(helpers::format_source(chained) == chained);
}

TEST_CASE("A lone argument ending in an aggregate hugs the parentheses in one pass") {
    const auto once{helpers::format_source(
        "const x = g(0 == [_]u128{ 0, 0x00000000000000000000000000000001, "
        "0x000000007FFFFFFFFFFFFFFE00000000, 0x000000007FFFFFFFFFFFFFFE00000000 });\n")};
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A struct literal argument opens on the call's line (#985)") {
    const std::string_view fields{".{ .safety = true, .slab_len = 4096uz, }"};

    // In a type annotation, the lone literal hugs the parentheses as it does in an expression
    const auto annotated{helpers::format_source(fmt::format(
        "let mut gpa: GeneralPurposeAllocator({}) = .new(counting.allocator());\n", fields))};
    CHECK(annotated == "let mut gpa: GeneralPurposeAllocator(.{\n"
                       "    .safety = true,\n"
                       "    .slab_len = 4096uz,\n"
                       "}) = .new(counting.allocator());\n");
    CHECK(helpers::format_source(annotated) == annotated);

    // A last literal argument hugs too, with the arguments before it on the call's line
    const auto last{helpers::format_source(fmt::format("let mut h = make(a, {});\n", fields))};
    CHECK(last == "let mut h = make(a, .{\n"
                  "    .safety = true,\n"
                  "    .slab_len = 4096uz,\n"
                  "});\n");
    CHECK(helpers::format_source(last) == last);
    const auto last_type{
        helpers::format_source(fmt::format("let mut h: Make(u8, {}) = undefined;\n", fields))};
    CHECK(last_type == "let mut h: Make(u8, .{\n"
                       "    .safety = true,\n"
                       "    .slab_len = 4096uz,\n"
                       "}) = undefined;\n");
    CHECK(helpers::format_source(last_type) == last_type);

    // Nested calls hug all the way in
    const auto nested{
        helpers::format_source(fmt::format("let x: A(B({})) = undefined;\n", fields))};
    CHECK(nested == "let x: A(B(.{\n"
                    "    .safety = true,\n"
                    "    .slab_len = 4096uz,\n"
                    "})) = undefined;\n");
    CHECK(helpers::format_source(nested) == nested);

    // What fits stays on one line, and a call's own trailing comma keeps one argument per line
    round_trips("const x = make(a, .{ .b = 1 });");
    CHECK(helpers::format_source("const x = make(a, .{ .b = 1 },);\n") ==
          "const x = make(\n    a,\n    .{ .b = 1 },\n);\n");

    // Leading arguments that don't fit on the call's line put every argument on its own
    const auto long_head{helpers::format_source(
        "const x = make(first_long_argument_name, second_long_argument_name, .{ .a = 1, .b = 2 "
        "});\n",
        60)};
    CHECK(long_head == "const x = make(\n"
                       "    first_long_argument_name,\n"
                       "    second_long_argument_name,\n"
                       "    .{ .a = 1, .b = 2 },\n"
                       ");\n");
    CHECK(helpers::format_source(long_head, 60) == long_head);

    // A leading call that would have to break to fit doesn't hug either
    const auto broken_head{helpers::format_source(
        "const x = make(build(first_long_argument_name, second_long_argument_name), .{ .a = 1, "
        ".b = 2, });\n",
        60)};
    CHECK(broken_head.starts_with("const x = make(\n"));
    CHECK(helpers::format_source(broken_head, 60) == broken_head);

    // A short leading call stays flat on the call's line
    const auto call_head{
        helpers::format_source("const x = make(counting.allocator(), .{ .a = 1, .b = 2, });\n")};
    CHECK(call_head == "const x = make(counting.allocator(), .{\n    .a = 1,\n    .b = 2,\n});\n");
    CHECK(helpers::format_source(call_head) == call_head);
}

TEST_CASE("A comment in an empty block keeps the closing brace on its own line (#639)") {
    round_trips("const f = fn(): void {\n    if (c) { // done\n    }\n};");
    round_trips("const I = interface {\n    const g = fn(): void {\n        if (c) { // done\n"
                "        }\n    };\n};");
}

TEST_CASE("A comment after a one-line interface stays after it (#640)") {
    round_trips(
        "const f = fn(): void {\n    const I = interface { const g = fn(): void; }; // note\n};");

    // A member's own comment breaks the body so the comment ends the member's line
    round_trips("const I = interface {\n    const g = fn(): void; // note\n};");
}

TEST_CASE("An if expression followed by an operator or a call keeps its grouping (#641)") {
    round_trips("const f = fn(): void {\n    return (if (c) 0)();\n};");
    round_trips("const f = fn(): void {\n    x = (if (c) 0) ^ 1;\n};");
    round_trips("const f = fn(): void {\n    x = (if (c) 0 else 1) + 2;\n};");
    round_trips("const f = fn(): void {\n    x = 2 + if (c) 0 else 1;\n};");
}

TEST_CASE("A lone match argument formats alike on both passes (#643)") {
    const auto once{helpers::format_source(
        "const f = fn(): void {\n    0(match (s.seek(5)) { .ok => 0, .err => 0 | 0 == "
        ".invalid_inpute == .invalid_input });\n};\n")};
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("The rest of a line goes on from where a broken fill stopped (#644)") {
    const auto once{helpers::format_source(
        "const f = fn(): void {\n    return [_]@TypeOf(0){ 0, 0 }{ .width = .of(0), .zero = true } "
        "+ @intCast(i32, s.len) + 0[0] + 00;\n};\n")};
    CHECK(once.contains("+ @intCast(i32, s.len) + 0[0] +\n"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE(
    "An if expression as an assignment target or a postfix operand keeps its grouping (#653)") {
    round_trips("const f = fn(): void {\n    return (if (c) 0) = 0;\n};");
    round_trips("const f = fn(): void {\n    (^(if (c) 0)?);\n};");
    round_trips("const f = fn(): void {\n    x = (if (c) 0 else 1)?;\n};");
}

TEST_CASE("A range keeps a space before an operand starting with a dot (#659)") {
    CHECK(helpers::format_source("const f = fn(): void {\n    _ = 0[.. .pos];\n};\n") ==
          "const f = fn(): void {\n    _ = 0[.. .pos];\n};\n");
    CHECK(helpers::format_source("const f = fn(): void {\n    x = (a)..  .b;\n};\n") ==
          "const f = fn(): void {\n    x = (a).. .b;\n};\n");
    round_trips("const f = fn(): void {\n    for (0..b.len) |i| {}\n    x = a..=.c;\n};");
}

TEST_CASE("A member's trailing doc comment can follow its broken value (#660)") {
    const auto once{
        helpers::format_source("const E = enum : i32 {\n    A = 0{0, }/// progress\n};\n")};
    CHECK(once == "const E = enum : i32 {\n    A = 0{\n        0,\n    }, /// progress\n};\n");
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A parameter's trailing doc comment can follow its broken type (#915)") {
    const auto once{helpers::format_source("const f = fn(\n    /// the first\n    a: i32,\n    "
                                           "b: blk: { break :blk i32; }, /// the second\n): i32 "
                                           "{\n    return a + b;\n};\n")};
    CHECK(once.contains("    }, /// the second\n"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("An argument holding a block breaks its call's list on the first pass (#661)") {
    const auto once{helpers::format_source(
        "const f = fn(): void {\n    if (@bitCast(u64, 0) != 0)\n    if (@bitCast(0, 0) != "
        "0x3ff6a09e667f3bcdu64)\n    if (@bitCast(u0, if (0) { 0; }) = 0) {}\n};\n")};
    CHECK(once.contains("if (@bitCast(u64, 0) != 0) if"));
    CHECK(helpers::format_source(once) == once);
}

TEST_CASE("A comment after a one-line empty block stays after it (#667)") {
    CHECK(helpers::format_source("const f = fn(): void {\n    if (c) {\n    } // brace\n};\n") ==
          "const f = fn(): void {\n    if (c) {} // brace\n};\n");
    round_trips("const f = fn(): void {\n    if (c) {} // brace\n};");
    round_trips("const f = fn(): void {\n    if (c) { // head\n    }\n};");
}

TEST_CASE("A comment by a match's closing brace takes no arm comma (#668)") {
    CHECK(helpers::format_source(
              "const f = fn(): void {\n    match (x) {\n        _ => 0,\n    }// 16\n};\n") ==
          "const f = fn(): void {\n    match (x) {\n        _ => 0,\n    } // 16\n};\n");
    round_trips("const f = fn(): void {\n    match (x) {\n        _ => 0, // own\n        // "
                "inside\n    } // after\n};");
}

TEST_CASE("A labeled comptime block keeps comptime ahead of its label (#698)") {
    CHECK(helpers::format_source("const f = fn(): comptime blk: {\n};\n") ==
          "const f = fn(): comptime blk: {};\n");
    round_trips("const x = comptime blk: {\n    break :blk 1;\n};");
    round_trips("const y = blk: {\n    break :blk comptime {\n        2;\n    };\n};");
}

TEST_CASE("A broken match arm with a guard takes no comma before it (#683)") {
    const auto once{helpers::format_source(
        "const f = fn(): void {\n    match (x) { 0{0, }, 0 if v => 0, _ => 1 }\n};\n")};
    CHECK(once.contains("        0\n        if v => 0,\n"));
    CHECK(helpers::format_source(once) == once);
    round_trips(
        "const f = fn(): void {\n    match (x) {\n        0, 1 if v => 0,\n        _ => 1,\n    "
        "}\n};");
}

TEST_CASE("A member access on an integer literal keeps it apart from the dot (#642)") {
    CHECK(helpers::format_source("const T = [2] 0 .X{ 1, 2 };\n") ==
          "const T = [2](0).X{ 1, 2 };\n");
    round_trips("const T = [2](0).X{ 1, 2 };");
}

TEST_CASE("A labeled loop's else arm keeps the `;` ending the label's body (#716)") {
    round_trips("const f = fn(): void {\n    g(blk: while (c) {} else 0;);\n};");
    round_trips("const v = g(x, blk: if (c) 0 else 1;);");
    round_trips("const f = fn(): void {\n    blk: while (c) {} else 0;\n};");
}

TEST_CASE("An if arm's `;` ends the expression, so what follows an if is grouped (#714)") {
    round_trips("const v = a == (if (c) 0 else 1) and b;");
    round_trips("const v = f((if (c) 0 else 1) + 2);");
    CHECK(helpers::format_source("const v = (if (c) 0 else 1;);\n") ==
          "const v = (if (c) 0 else 1);\n");
}

TEST_CASE("A discard or interface constant ending in an if arm writes one `;` (#718)") {
    CHECK(helpers::format_source("const f = fn(): void {\n    _ = if (c) 0; g();\n};\n") ==
          "const f = fn(): void {\n    _ = if (c) 0;\n    g();\n};\n");
    round_trips("const f = fn(): void {\n    _ = if (c) 0 else 1;\n    g();\n};");
    round_trips(
        "const I = interface {\n    const N: i32 = if (c) 0 else 1;\n    const M: i32;\n};");
}

TEST_CASE("An integer literal in an impl head keeps apart from the dot with a space (#715)") {
    CHECK(helpers::format_source("impl 0x1F.X {}\n") == "impl 0x1F .X {}\n");
    round_trips("impl 0 .X for 1 .Y {}");
}

TEST_CASE("An integer literal after `impl` in a signature keeps apart from the dot with a space") {
    round_trips("const f = fn(it: impl 0x1F .X): i32;");
    round_trips("const f = fn(): impl 0x1F .X;");
    round_trips("const f = fn(it: impl (0x1F .X + 0 .Y)): i32;");
}

TEST_CASE("A comment after a one-line block's `}` stays after it as the block breaks (#725)") {
    CHECK(helpers::format_source("const f = fn(): i32 { return 1; }; /// t\n") ==
          "const f = fn(): i32 {\n    return 1;\n}; /// t\n");
    CHECK(helpers::format_source("const f = fn(): i32 { return 1; }; // c\n") ==
          "const f = fn(): i32 {\n    return 1;\n}; // c\n");
    round_trips("const f = fn(): i32 {\n    return 1; // stays\n};");
}

TEST_CASE("Positional `.name` entries in `.{ ... }` round-trip (#748)") {
    round_trips("const xs: [2]C = .{ .red, .green };");
    round_trips("const v = match (xs) {\n    .{ .none, _ } => 1,\n    _ => 0,\n};");
    round_trips("const p: P = .{ .x = 1, .y = .red };");
}

TEST_CASE("A match on several values lays out like any initializer and pattern") {
    round_trips(R"(const v = match (.{ a, b }) {
    .{ _, .none } => 1,
    .{ .some(|x|), .some(|y|) } if y > x => 2,
    _ => 0,
};)");
    round_trips(R"(const v = match (.{ .left = a, .right = b }) {
    .{ .right = .none } => 1,
    _ => 0,
};)");

    // A long list of values breaks one per line, as a trailing comma does
    round_trips(R"(const v = match (.{
    first_long_value_name,
    second_long_value_name,
    third_long_value_name,
    fourth_long_value_name,
}) {
    _ => 0,
};)");
    CHECK(helpers::format_source("const v = match (.{ a, b, }) { _ => 0 };") ==
          "const v = match (.{\n    a,\n    b,\n}) { _ => 0 };\n");
}

TEST_CASE("A closure's capture clause stays on its return type's line") {
    round_trips(R"(const f = fn(): void {
    let closer = fn(lhs: i32, rhs: i32): bool |&target, &mut calls, mut n, k| {
        return lhs < rhs;
    };
};)");
    round_trips(R"(const f = fn(): void {
    let add = fn(x: i32): i32 |off = base * 2, mut total = 0| {
        return x + off;
    };
    let g = fn(): i32 |&log| {
        return log;
    };
};)");

    // A clause too long for its line breaks one capture per line, as a trailing comma does
    round_trips(R"(const f = fn(): void {
    let g = fn(): i32 |
        &first_long_capture_name,
        &mut second_long_capture_name,
        third_long_capture_name,
    | {
        return 0;
    };
};)");
}

TEST_CASE("A list that breaks leaves what is around it as it is once its comma is read back") {
    const std::string_view body{GENERATE(
        as<std::string_view>{},
        "if (alignment <= malloc_alignment) return to_option(c_malloc(len));",
        "check([_]i32{ 5, 4, 3, 2, 1, 0, -1, -2 }, [_]i32{ -2, -1, 0, 1, 2, 3, 4, 5 });",
        "let .{ |add_res|, |overflow| } = @addWithOverflow(first_operand, second_operand);",
        "_ = table.insert_at_index(Entry.hash_of(50), index, .{ .key = 50, .value = 500 });",
        "let layout: TableLayout = .new(struct { a: u64, b: u8 });",
        "f[@intCast(usize, jx + i)] = @floatFromInt(a_value_too_long_to_stay_put);")};
    const auto             width{GENERATE(as<u16>{}, 100, 60, 40, 30, 20)};
    const auto             indent{GENERATE(as<u16>{}, 4, 2)};
    const auto             source{fmt::format("const run = fn(): void {{\n    {}\n}};\n", body)};

    helpers::stays_formatted(source, width, indent);
}

TEST_CASE("A line breaks where the rest of it fits, on the first pass") {
    struct layout {
        std::string_view statement;
        std::string_view laid_out;
    };
    const auto [statement, laid_out]{GENERATE(values<layout>({
        // The value after the `=` can't move to the next line whole, so the pattern breaks
        {"let .ready(|out|) = task.future.poll_cancel(cx) else return;",
         "    let .ready(\n"
         "        |out|,\n"
         "    ) = task.future.poll_cancel(\n"
         "        cx,\n"
         "    ) else return;\n"},
        // Arguments ahead of a hugged literal stay on its line
        {"_ = insert(hash_of(key), .{ .key = key, .value = 0 });",
         "    _ = insert(hash_of(key), .{\n"
         "        .key = key,\n"
         "        .value = 0,\n"
         "    });\n"},
        // Breaking the condition wouldn't make the rest fit
        {"if (i % 16 == 0) std.thread.yield_to_the_others_now();",
         "    if (i % 16 == 0) std.thread.yield_to_the_others_now();\n"},
    }))};
    const auto formatted{helpers::format_source(
        fmt::format("const run = fn(): void {{\n    {}\n}};\n", statement), 40)};
    CHECK(formatted == fmt::format("const run = fn(): void {{\n{}}};\n", laid_out));
    helpers::stays_formatted(formatted, 40);
}

TEST_CASE("A lone type argument hugs its parentheses only when it can't be whole on a line") {
    // Whole on a line of its own, in a call and in a type
    constexpr std::string_view whole{"const a = f(\n"
                                     "    struct { first: i32, second: i32 },\n"
                                     ").another_call;\n"
                                     "const b: Option(\n"
                                     "    struct { first: i32, second: i32 }\n"
                                     ") = a_value_of_it;\n"};
    CHECK(format_source("const a = f(struct { first: i32, second: i32 }).another_call;\n"
                        "const b: Option(struct { first: i32, second: i32 }) = a_value_of_it;\n",
                        44) == whole);
    helpers::stays_formatted(whole, 44);

    constexpr std::string_view hugged{"const a = f(struct {\n"
                                      "    first: i32,\n"
                                      "    second: i32,\n"
                                      "}).another_call;\n"
                                      "const b: Option(struct {\n"
                                      "    first: i32,\n"
                                      "    second: i32,\n"
                                      "}) = a_value_of_it;\n"};
    CHECK(format_source("const a = f(struct { first: i32, second: i32 }).another_call;\n"
                        "const b: Option(struct { first: i32, second: i32 }) = a_value_of_it;\n",
                        34) == hugged);
    helpers::stays_formatted(hugged, 34);
}

TEST_CASE("A list that a later one's break would let stay whole does") {
    constexpr std::string_view source{
        "pub const Number = interface : ops.Add(@This())(Output = @This()) + "
        "ops.Sub(@This())(Output = @This()) + ops.Mul(@This())(Output = @This()) + "
        "ops(!@implements(bool, Number) and !@implements([]u8, Number))(@This())(Output = "
        "@This()) + std.cmp.PartialComparable + std.Copy {\n    const ZERO: @This();\n};\n"};
    for (const u16 width : {u16{100}, u16{80}, u16{60}}) {
        helpers::stays_formatted(source, width);
    }
}

TEST_CASE("An arm's trailing comma doesn't decide how what holds it is laid out") {
    constexpr std::string_view source{
        "const a = [_]@TypeOf(@cfgValue([_]u64{ 0x078644FA00000000, 0xFFFFFFFD00000001 }, "
        "ptr_bits == 9, => 10, _ => 20)){ 1 };\n"};
    for (const u16 width : {u16{100}, u16{60}, u16{40}}) {
        helpers::stays_formatted(source, width);
    }
}

TEST_CASE("A long run of calls that hug is laid out in no time") {
    std::string body;
    for (usize i{0}; i < 60; ++i) { body += "if (a(b())) "; }
    const auto source{
        fmt::format("const f = fn(): void {{\n    {}{}(1);\n}};\n", body, std::string(300, 'g'))};
    CHECK_FALSE(format_source(source, 300).empty());
}

TEST_CASE("A blank line between fields or variants is kept (#1456)") {
    constexpr std::string_view source{R"(const S = struct {
    level: u32,

    claimed_cells: u32,
    target_percentage: f32 = 0.75, // of the area

    // how often a cell splits
    split_multiplier: u32,

    @[align(8)] aligned: u32,

    @cfg (os == .linux) {
        fd: i32,

        flags: u32,
    } else { handle: usize }

    last: u8,
};

const U = union(enum) {
    a: i32,

    b: f32,
    c: void,
};

const E = enum {
    A,

    B = 4,
    C,

    _,
};

const I = interface {
    const first = fn(&self): i32;
    const second = fn(&self): i32;

    const third = fn(&self): i32;
};

const M = struct {
    a: i32,

    const x = 1;

    @cfg (os == .linux) {
        const y = 2;

        const z = 3;
    }

    const w = 4;
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("Blank lines between fields collapse to one, whatever whitespace they hold") {
    CHECK(format_source(R"(const S = struct { a: i32,
    
	

    b: i32 };)") == R"(const S = struct {
    a: i32,

    b: i32,
};
)");
    CHECK(format_source(R"(const S = struct {

    a: i32,

};)") == R"(const S = struct {
    a: i32,
};
)");
}

TEST_CASE("A field that only starts on a later line gains no blank line above") {
    CHECK(format_source(R"(const S = struct {
    a: i32,
    @[align(8)]
    b: i32
    ,
    c: i32,
};)") == R"(const S = struct {
    a: i32,
    @[align(8)] b: i32,
    c: i32,
};
)");
    // The blank line below `_` isn't one above it
    CHECK(format_source(R"(const E = enum { A, _,

    const x = 1; };)") == R"(const E = enum {
    A,
    _,

    const x = 1;
};
)");
}

TEST_CASE("A comment above an enum's `_` stays there") {
    constexpr std::string_view source{R"(const E = enum {
    A,

    // anything else
    _,

    const x = 1;
};
)"};
    CHECK(format_source(source) == source);
}

TEST_CASE("An attributed import or impl that breaks after its list gains no blank line above") {
    const std::string_view source{
        GENERATE(as<std::string_view>{},
                 "import \"a.gh\" as a;\n@[testing] import \"limits.gh\" as limits;\nimport "
                 "\"b.gh\" as b;\n",
                 "const A = 1;\n@[testing] impl Show for Long {}\nconst B = 2;\n")};
    const auto width{GENERATE(as<u16>{}, 100, 30, 20)};

    helpers::stays_formatted(source, width);
    CHECK_FALSE(helpers::format_source(source, width).contains("\n\n@["));
}

// Every std file at several widths: slow, for changes to the layout engine
TEST_CASE("Formatting std again changes nothing at any width", "[.fmt-settle]") {
    const auto std_dir{UNWRAP(mod::find_stdlib()).parent_path()};
    for (const auto& entry : std::filesystem::recursive_directory_iterator{std_dir.parent_path()}) {
        if (!entry.is_regular_file() || entry.path().extension() != ".gh") { continue; }
        const auto source{path_utils::read_file(entry.path())};
        INFO(entry.path().string());
        for (const u16 width : {u16{100}, u16{80}, u16{60}, u16{40}, u16{30}}) {
            helpers::stays_formatted(source, width);
        }
    }
}

TEST_CASE("formatter lays a probe's block out as any block") {
    CHECK(format_source("const ok=@compiles({_=a+b;});") ==
          "const ok = @compiles({\n    _ = a + b;\n});\n");
    CHECK(format_source("const none = @compileErrors({ });") ==
          "const none = @compileErrors({});\n");
    round_trips(R"(const describe = fn(v: &auto): i32 {
    if comptime (@compiles({
        _ = v.show();
    })) {
        return v.show();
    }
    const found = @compileErrors({
        // A comment inside the block stays with its statement
        let wrong: bool = v;
        comptime {
            _ = wrong;
        }
    });
    return @intCast(found.len);
};
)");
}

TEST_CASE("formatter keeps `@cfg` groups in interface and impl bodies") {
    round_trips(R"(const I = interface {
    Item: type;
    @[cfg(os == .linux)] Fd: type = i32;

    const N: i32;

    pub const a = fn(&self): i32;

    @cfg (os == .windows) {
        Handle: type;
        const LIMIT: i32 = 3;
        // why it is here
        pub const b = fn(&self): i32;

        pub const c = fn(&self): i32 {
            return 1;
        };
    } else {
        pub const b = fn(&self): u32;
    }

    pub const d = fn(&self): void;
};
)");
    round_trips(R"(impl I for S {
    pub const a = fn(&self): i32 {
        return 1;
    };

    @cfg (os == .windows) {
        pub const b = fn(&self): i32 {
            return 2;
        };
    }

    pub const d = fn(&self): void {};
}
)");
}

TEST_CASE("`pub(mod)` and `pub(package)` go wherever `pub` does") {
    CHECK(format_source("pub (mod)  const x = 1;") == "pub(mod) const x = 1;\n");
    CHECK(format_source("pub( package ) import std;") == "pub(package) import std;\n");
    CHECK(format_source("pub(mod) extern const f: extern fn(): void;") ==
          "pub(mod) extern const f: extern fn(): void;\n");
    CHECK(format_source("const S = struct {\n    pub(mod) mut a: i32,\n    pub(package) mod: i32,\n"
                        "    pub(package) const f = 1;\n};") ==
          "const S = struct {\n    pub(mod) mut a: i32,\n    pub(package) mod: i32,\n\n"
          "    pub(package) const f = 1;\n};\n");
    CHECK(format_source("const I = interface { pub(mod) const f = fn(&self): void; };") ==
          "const I = interface { pub(mod) const f = fn(&self): void; };\n");
}

TEST_CASE("formatter writes one `;` after a type that ends in an arm") {
    const auto* type{GENERATE("if (c) u8 else i8",
                              "if (c) u8",
                              "fn(a: i32): if (c) u8 else i8",
                              "if (c) fn(): if (d) u8 else i8 else i8",
                              "if (c) break",
                              "if (c) return 1; else continue",
                              "fn(): if (c) u8 else return")};
    const auto  source{fmt::format("extern const a: {0};\n\nconst I = interface {{\n"
                                   "    A: {0};\n    B: X = {0};\n\n    const c: {0};\n\n"
                                   "    const d = fn(): {0};\n    pub const e = fn(): void;\n}};\n",
                                   type)};
    CAPTURE(source);
    CHECK(format_source(source) == source);
}

TEST_CASE("formatter keeps the names an import takes") {
    CHECK(format_source("import std   as .{.|Option|,.mem=.{.|Allocator|}};") ==
          "import std as .{ .|Option|, .mem = .{ .|Allocator| } };\n");
    CHECK(format_source("@[testing] pub import \"a.gh\" as .{ .one = |uno| };") ==
          "@[testing] pub import \"a.gh\" as .{ .one = |uno| };\n");
    CHECK(format_source("/// Docs\npub import std as .{.|mem|};") ==
          "/// Docs\npub import std as .{ .|mem| };\n");
    // A list with a trailing comma stays one name to a line, and a comment stays by its name
    const std::string_view spread{
        "import std as .{\n    .|Option|, // held or not\n    .|mem|,\n};\n"};
    CHECK(format_source(spread) == spread);
}

} // namespace ghoti::tests
