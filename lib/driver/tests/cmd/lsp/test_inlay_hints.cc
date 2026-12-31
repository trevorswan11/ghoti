#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"

namespace ghoti::tests {

namespace {

const auto URI{lsp_session::document_uri("inlay_hints.gh")};

// Each hint as `line:character label`, in the order the server gave them
[[nodiscard]] auto hints_of(lsp_session& session, std::string_view uri)
    -> std::vector<std::string> {
    const auto response = session.request("textDocument/inlayHint",
                                          {{"textDocument", {{"uri", uri}}},
                                           {"range",
                                            {{"start", {{"line", 0}, {"character", 0}}},
                                             {"end", {{"line", 1'000}, {"character", 0}}}}}});
    std::vector<std::string> out;
    const auto               hints{response["result"]};
    for (usize i{0}; i < hints.size(); ++i) {
        const auto hint{hints[i]};
        out.push_back(std::to_string(read<usize>(hint["position"]["line"])) + ":" +
                      std::to_string(read<usize>(hint["position"]["character"])) + " " +
                      read<std::string>(hint["label"]));
    }
    return out;
}

constexpr std::string_view SOURCE{R"(const Point = struct {
    x: i32,
    pub const new = fn(x: i32): Point { return .{ .x = x }; };
    pub const grow = fn(&mut self, by: i32): void { self.x += by; };
};

const area = fn(width: i32, height: i32): i32 { return width * height; };
const set_width = fn(width: i32): i32 { return width; };

pub const main = fn(): i32 {
    let mut p = Point.new(1);
    const width = 2;
    const sum = area(width, 3) + set_width(4);
    p.grow(sum);
    const items = [_]i32{ 1, 2 };
    for (items) |item| { _ = item; }
    const flag: bool = true;
    _ = flag;
    return p.x;
};
)"};

} // namespace

TEST_CASE("ghoti lsp hints local types, parameter names and capture types") {
    lsp_session session;
    session.open(URI, SOURCE);
    CHECK(hints_of(session, URI) == std::vector<std::string>{
                                        "11:15 : comptime_int",
                                        "12:13 : i32",
                                        "12:28 height:",
                                        "13:11 by:",
                                        "14:15 : [2]i32",
                                        "15:21 : i32",
                                    });
}

TEST_CASE("ghoti lsp names the parameters after those a call left out (#1729)") {
    lsp_session session;
    session.open(URI, R"(const scaled = fn(comptime T: type, value: i32, factor: i32): T {
    return @intCast(value * factor);
};

pub const main = fn(): i32 {
    let n: i32 = scaled(3, 4);
    return n;
};
)");
    CHECK(hints_of(session, URI) == std::vector<std::string>{"5:24 value:", "5:27 factor:"});
}

TEST_CASE("ghoti lsp names the parameters around those that took their defaults (#1825)") {
    lsp_session session;
    session.open(
        URI, R"(const scaled = fn(comptime Out: type, comptime BASE: i32 = 10, value: i32): Out {
    return @intCast(value * BASE);
};

pub const main = fn(): i32 {
    let a: i32 = scaled(3);
    let b = scaled(i32, 4);
    return a + b;
};
)");
    CHECK(hints_of(session, URI) ==
          std::vector<std::string>{"5:24 value:", "6:9 : i32", "6:19 Out:", "6:24 value:"});
}

TEST_CASE("ghoti lsp names the right parameters when `self` is written and a type is left out") {
    lsp_session session;
    session.open(URI, R"(const Pool = struct {
    n: i32,
    pub const take = fn(&self, comptime Element: type, count: i32): Element {
        return @intCast(self.n * count);
    };
};

pub const main = fn(): i32 {
    let p: Pool = .{ .n = 2 };
    let a: i32 = Pool.take(&p, 4);
    let b: i32 = p.take(4);
    return a + b;
};
)");
    CHECK(hints_of(session, URI) == std::vector<std::string>{"9:31 count:", "10:24 count:"});
}

TEST_CASE("ghoti lsp hints a tuple's type and the names a destructuring binds") {
    lsp_session session;
    session.open(URI,
                 "const divmod = fn(a: u32, b: u32): struct { u32, u32 } {\n"
                 "    return .{ a / b, a % b };\n"
                 "};\n"
                 "pub const main = fn(): i32 {\n"
                 "    let t = .{ 1, true };\n"
                 "    let .{ |q|, |r| } = divmod(7, 2);\n"
                 "    _ = q + r;\n"
                 "    return t.0;\n"
                 "};\n");
    CHECK(hints_of(session, URI) == std::vector<std::string>{
                                        "4:9 : struct { i32, bool }",
                                        "5:13 : u32",
                                        "5:18 : u32",
                                    });
}

TEST_CASE("ghoti lsp reads which inlay hints to show from initializationOptions") {
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", false},
                                                      {"captureTypes", false},
                                                      {"selfReference", true},
                                                      {"implicitTypes", true}}}}}};
    session.open(URI, SOURCE);
    CHECK(hints_of(session, URI) == std::vector<std::string>{
                                        "2:47 Point",
                                        "13:4 &mut ",
                                    });
}

TEST_CASE("ghoti lsp hints what a parameter left to its default is, when asked to (#1825)") {
    constexpr std::string_view source{
        "const List = fn(comptime T: type): type { return struct { n: i32, pub const t = T; }; };\n"
        "const gather = fn(comptime C: type = List(u8), comptime N: i32 = 4, n: i32): C {\n"
        "    return .{ .n = n * N };\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let a = gather(1);\n"
        "    let b: List(u32) = gather(1);\n"
        "    let c = gather(List(u16), 1);\n"
        "    return a.n + b.n + c.n;\n"
        "};\n"};
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", false},
                                                      {"captureTypes", false},
                                                      {"defaultedTypes", true}}}}}};
    session.open(URI, source);
    CHECK(hints_of(session, URI) ==
          std::vector<std::string>{"5:19 C: List(u8),", "5:19 N: 4,", "6:30 N: 4,", "7:30 N: 4,"});

    // Off unless asked for
    lsp_session plain;
    plain.open(URI, source);
    for (const auto& hint : hints_of(plain, URI)) { CHECK(!hint.contains("N: 4")); }
}

TEST_CASE("ghoti lsp names the parameters of a method around those it left to their defaults") {
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", true},
                                                      {"captureTypes", false},
                                                      {"defaultedTypes", true}}}}}};
    session.open(URI, R"(const Pool = struct {
    n: i32,
    pub const take = fn(&self, comptime Out: type, comptime BASE: i32 = 10, value: i32): Out {
        return @intCast(self.n * value * BASE);
    };
    pub const size = fn(&self, comptime Unit: type = u8, count: i32): i32 {
        return @intCast(@sizeOf(Unit)) * count * self.n;
    };
};
const width = fn(comptime Item: type, comptime EXTRA: i32 = 4): i32 {
    return @intCast(@sizeOf(Item)) + EXTRA;
};

pub const main = fn(): i32 {
    let p: Pool = .{ .n = 2 };
    let a = p.take(i32, 4);
    let b = Pool.take(&p, i32, 4);
    let c = Pool.size(&p, 1);
    return a + b + c + width(u8) + width(u8,);
};
)");
    CHECK(hints_of(session, URI) == std::vector<std::string>{
                                        "15:19 Out:",
                                        "15:24 BASE: 10,",
                                        "15:24 value:",
                                        "16:26 Out:",
                                        "16:31 BASE: 10,",
                                        "16:31 value:",
                                        "17:26 Unit: u8,",
                                        "17:26 count:",
                                        "18:29 Item:",
                                        "18:31 , EXTRA: 4",
                                        "18:41 Item:",
                                        "18:44 EXTRA: 4",
                                    });
}

TEST_CASE("ghoti lsp says nothing of a default where each instance has its own") {
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", false},
                                                      {"captureTypes", false},
                                                      {"defaultedTypes", true}}}}}};
    session.open(
        URI,
        R"(const pick = fn(comptime T: type, comptime N: usize = @sizeOf(T)): usize { return N; };
const Box = fn(comptime T: type): type {
    return struct { v: T, pub const size = fn(&self): usize { _ = self; return pick(T); }; };
};
pub const main = fn(): i32 {
    let a: Box(u8) = .{ .v = 1 };
    let b: Box(u32) = .{ .v = 1 };
    return @intCast(a.size() + b.size());
};
)");
    CHECK(hints_of(session, URI).empty());
}

TEST_CASE("ghoti lsp hints what the end of a scope drops, when asked to") {
    constexpr std::string_view source{
        "const File = struct { fd: i32 };\n"
        "impl builtin.Drop for File { pub const drop = fn(&mut self): void { self.fd = 0; }; }\n"
        "const open = fn(fd: i32): File { return .{ .fd = fd }; };\n"
        "pub const main = fn(): i32 {\n"
        "    let a = open(1);\n"
        "    let mut b = open(2);\n"
        "    let gone = open(3);\n"
        "    b.fd += 1;\n"
        "    if (b.fd == 3) {\n"
        "        let inner = open(4);\n"
        "        builtin.drop(move a);\n"
        "        _ = inner.fd;\n"
        "    }\n"
        "    builtin.drop(move gone);\n"
        "    return b.fd;\n"
        "};\n"};
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", false},
                                                      {"captureTypes", false},
                                                      {"drops", true}}}}}};
    session.open(URI, source);
    CHECK(hints_of(session, URI) ==
          std::vector<std::string>{"12:5 drops inner", "15:1 drops b, a?"});

    // Off unless asked for
    lsp_session plain;
    plain.open(URI, source);
    for (const auto& hint : hints_of(plain, URI)) { CHECK(!hint.contains("drops")); }
}

TEST_CASE("ghoti lsp hints each value a scope drops, under the name it was given") {
    constexpr std::string_view source{
        "const File = struct { fd: i32 };\n"
        "impl builtin.Drop for File { pub const drop = fn(&mut self): void { self.fd = 0; }; }\n"
        "const Two = struct { x: File, y: File };\n"
        "const two = fn(): Two { return .{ .x = .{ .fd = 1 }, .y = .{ .fd = 2 } }; };\n"
        "pub const apart = fn(): i32 {\n"
        "    let .{ .x = |x|, .y = |y| } = two();\n"
        "    return x.fd + y.fd;\n"
        "};\n"
        "pub const given = fn(f: File, c: bool): i32 {\n"
        "    if (c) {\n"
        "        builtin.drop(move f);\n"
        "        return 1;\n"
        "    } else {\n"
        "        return 2;\n"
        "    }\n"
        "};\n"
        "pub const some = fn(o: builtin.Option(File)): i32 {\n"
        "    if (move o) |held| {\n"
        "        return held.fd;\n"
        "    }\n"
        "    return 0;\n"
        "};\n"
        "pub const block = fn(): i32 {\n"
        "    let\n"
        "        f=blk: { break :blk File{ .fd = 1 }; };\n"
        "    return f.fd;\n"
        "};\n"};
    lsp_session session{{.initialization_options = {{"inlayHints",
                                                     {{"variableTypes", false},
                                                      {"parameterNames", false},
                                                      {"captureTypes", false},
                                                      {"drops", true}}}}}};
    session.open(URI, source);
    CHECK(hints_of(session, URI) ==
          std::vector<std::string>{
              "7:1 drops y, x", "15:1 drops f?", "19:5 drops held", "26:1 drops f"});
}

TEST_CASE("ghoti lsp hints only the range asked for") {
    lsp_session session;
    session.open(URI, SOURCE);
    const auto response = session.request("textDocument/inlayHint",
                                          {{"textDocument", {{"uri", URI}}},
                                           {"range",
                                            {{"start", {{"line", 12}, {"character", 0}}},
                                             {"end", {{"line", 12}, {"character", 100}}}}}});
    CHECK(response["result"].size() == 2);
}

TEST_CASE("ghoti lsp hints the type an implicit access or initializer stands for") {
    lsp_session session{{.initialization_options = {
                             {"inlayHints", {{"variableTypes", false}, {"implicitTypes", true}}}}}};
    session.open(URI, R"(const Color = enum { red, green };
const Pair = struct { a: i32, b: i32 };
pub const main = fn(): i32 {
    const c: Color = .green;
    const p: Pair = .{ .a = 1, .b = 2 };
    _ = c;
    return p.a;
};
)");
    CHECK(hints_of(session, URI) == std::vector<std::string>{"3:21 Color", "4:20 Pair"});
}

TEST_CASE("ghoti lsp leaves a generic body's types unhinted, since analysis typed one instance") {
    lsp_session session;
    session.open(URI, R"(pub const first = fn(comptime T: type, items: []T): T {
    const head = items[0];
    return head;
};

pub const main = fn(): i32 {
    const xs = [_]i32{ 4 };
    return first(i32, xs[0..]);
};
)");
    CHECK(hints_of(session, URI) == std::vector<std::string>{"6:12 : [1]i32", "7:22 items:"});
}

} // namespace ghoti::tests
