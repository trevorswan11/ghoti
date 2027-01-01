#include <algorithm>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto
raised_with_import(std::string_view src, std::string_view other_source, sema::error code) -> bool {
    const auto found{helpers::analysis_diagnostics(
        src, {helpers::mock_file{.path = "other.gh", .source = other_source}})};
    return std::ranges::any_of(found.errors, [&](const auto& d) { return d.get_error() == code; });
}

// Whether analyzing `src` reports `code`
[[nodiscard]] auto checker_raised(std::string_view src, sema::error code) -> bool {
    const auto found{helpers::analysis_diagnostics(src)};
    return std::ranges::any_of(found.errors, [&](const auto& d) { return d.get_error() == code; });
}

} // namespace

TEST_CASE("a requirement may return a type built from what an `auto` parameter is given") {
    // Checked as the language server checks a module, with no call to bind the parameter
    const auto found{helpers::analysis_diagnostics(R"(
        const Wrap = fn(comptime T: type): type { return struct { v: T }; };
        const Maker = interface {
            pub const make = fn(&self, from: auto): Wrap(@TypeOf(from));
            pub const twice = fn(&self, from: auto): Wrap(Wrap(@TypeOf(from))) {
                return .{ .v = self.make(from) };
            };
        };
        const S = struct {};
        impl Maker for S {
            pub const make = fn(&self, from: auto): Wrap(@TypeOf(from)) {
                _ = self;
                return .{ .v = from };
            };
        }
        pub const main = fn(): i32 {
            let s: S = .{};
            let n: i32 = 21;
            return s.twice(n).v.v * 2;
        };
    )")};
    INFO(fmt::format("{}", found.errors.size()));
    CHECK(found.errors.empty());
}

TEST_CASE("a signature is judged alike in a function, a method and a requirement") {
    constexpr std::string_view prelude{R"(
const Wrap = fn(comptime T: type): type { return struct { v: T }; };
const Hidden = opaque;
const Shape = interface { pub const area = fn(&self): i32; };
)"};
    const auto*                signature{GENERATE("x: []auto): i32",
                                                  "x: &auto): i32",
                                                  "x: Wrap(auto)): i32",
                                                  "x: &Wrap(auto)): i32",
                                                  "x: []Wrap(auto)): i32",
                                                  "x: auto): Wrap(@TypeOf(x))",
                                                  "x: impl Shape): i32",
                                                  "x: &dyn Shape): i32",
                                                  "x: ^Hidden): i32",
                                                  "x: Hidden): i32",
                                                  "x: i32): Hidden",
                                                  "x: dyn Shape): i32",
                                                  "x: i32): dyn Shape",
                                                  "x: Shape): i32",
                                                  "x: [-1]u8): i32",
                                                  "x: Missing): i32")};
    CAPTURE(signature);
    const auto codes{[&](std::string_view form) {
        return helpers::resolver_error_codes(
            fmt::format("{}{}", prelude, fmt::format(fmt::runtime(form), signature)));
    }};
    const auto function{codes("const f = fn({} {{ @panic(\"x\"); }};\n")};
    CHECK(
        codes(
            "const S = struct {{ a: i32, pub const f = fn(&self, {} {{ @panic(\"x\"); }}; }};\n") ==
        function);
    CHECK(codes("const I = interface {{ pub const f = fn(&self, {}; }};\n") == function);
    CHECK(codes("const I = interface {{ pub const f = fn(&self, {} {{ @panic(\"x\"); }}; }};\n") ==
          function);
}

TEST_CASE("an inherent impl block resolves in phase 1") {
    helpers::expect_accepted(R"(
        const S = struct { x: i32 };

        impl S {
            pub const fromRaw = fn(v: i32): @This() { return .{ .x = v }; };
        }
)");
}

TEST_CASE("a trait impl block resolves in phase 1") {
    helpers::expect_accepted(R"(
        const S = struct { x: i32 };
        const W = interface { pub const write = fn(&mut self): void; };

        impl W for S {
            pub const write = fn(&mut self): void {};
        }
)");
}

TEST_CASE("a parameterized impl is accepted but left un-resolved in phase 1") {
    helpers::expect_accepted(R"(
        const S = struct { x: i32 };

        impl(P: type) S {
            pub const tag = fn(): void {};
        }
)");
}

TEST_CASE("a conforming trait impl passes and its method is callable") {
    helpers::expect_accepted(R"(
        const W = interface {
            pub const write = fn(&mut self, b: []u8): usize;
            pub const flush = fn(&mut self): void;
        };
        const File = struct { fd: i32 };
        impl W for File {
            pub const write = fn(&mut self, b: []u8): usize { return b.len; };
            pub const flush = fn(&mut self): void {};
        }
        const use = fn(f: &mut File): usize {
            f.flush();
            return f.write("hi");
        };
)");
}

TEST_CASE("a missing requirement is reported") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const write = fn(&mut self): void; pub const flush = fn(&mut self): void; };
        const F = struct { x: i32 };
        impl W for F { pub const write = fn(&mut self): void {}; }
)",
                          sema::error::MISSING_IMPL_METHOD));
}

TEST_CASE("a function in the type's body meets a requirement its impl leaves out (#882)") {
    helpers::expect_accepted(R"(
        const W = interface {
            pub const write = fn(&mut self, b: []u8): usize;
            pub const flush = fn(&mut self): void;
        };
        const File = struct {
            fd: i32,
            pub const write = fn(&mut self, b: []u8): usize { return b.len; };
        };
        impl W for File { pub const flush = fn(&mut self): void {}; }
        const use = fn(f: &mut File): usize {
            f.flush();
            return f.write("hi");
        };
)");
}

TEST_CASE("a body function meeting a requirement is checked against it (#882)") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const size = fn(&self): usize; };
        const F = struct { x: i32, pub const size = fn(&self): bool { return true; }; };
        impl W for F {}
)",
                          sema::error::IMPL_SIGNATURE_MISMATCH));
    CHECK(helpers::raised(R"(
        const W = interface { pub const read = fn(&self): i32; };
        const F = struct { x: i32, pub const read = fn(&mut self): i32 { return self.x; }; };
        impl W for F {}
)",
                          sema::error::IMPL_SELF_MISMATCH));
    CHECK(helpers::raised(R"(
        const W = interface { pub const read = fn(&self): i32; };
        const F = struct { x: i32, pub const read = fn(&self, n: i32): i32 { return n; }; };
        impl W for F {}
)",
                          sema::error::IMPL_SIGNATURE_MISMATCH));
}

TEST_CASE("an impl whose parameters only its interface fixes has to meet it") {
    const auto source{[](std::string_view body) {
        return fmt::format(R"(
const Shape = fn(comptime T: type): type {{
    return interface {{ const area = fn(&self, t: T): i32; }};
}};
const Code = struct {{ x: i32 }};
impl(E: type) Shape(E) for Code {{ {} }}
const use = fn(comptime X: type, x: &X): i32 where X: Shape(i32) {{ return x.area(1i32); }};
pub const main = fn(): i32 {{ let c: Code = .{{ .x = 1 }}; return use(Code, &c); }};
)",
                           body);
    }};
    helpers::expect_accepted(
        source("const area = fn(&self, t: E): i32 { _ = t; return self.x; };"));
    CHECK(helpers::raised(source(""), sema::error::MISSING_IMPL_METHOD));
    CHECK(helpers::raised(source("const area = fn(&self): i32 { return self.x; };"),
                          sema::error::IMPL_SIGNATURE_MISMATCH));
}

TEST_CASE("an impl's method with no `self` needs a body as any other") {
    const auto impl{
        GENERATE(as<std::string_view>{},
                 "impl builtin.From(i32) for Code { const from = fn(e: i32): Code; }",
                 "impl(E: type) builtin.From(E) for Code { const from = fn(e: E): Code; }")};
    CAPTURE(impl);
    CHECK(helpers::raised(fmt::format(R"(
const Code = struct {{}};
{}
const fails = fn(): builtin.Result(i32, i32) {{ return .err(1); }};
pub const each = fn(): builtin.Result(i32, Code) {{ return fails()?; }};
)",
                                      impl),
                          sema::error::FUNCTION_DECLARATION_MISSING_BODY));
}

TEST_CASE("`?` through an impl of `From` that lacks `from` is an error") {
    const auto impl{
        GENERATE(as<std::string_view>{},
                 "impl builtin.From(High) for Code {}",
                 "impl(E: type) builtin.From(E) for Code {}",
                 "impl(E: type) builtin.From(E) for Code where (@typeInfo(E) == .enum) {}")};
    CAPTURE(impl);
    CHECK(helpers::raised(fmt::format(R"(
const Code = struct {{}};
const High = enum {{ c }};
const high = fn(): builtin.Result(i32, High) {{ return .err(.c); }};
pub const each = fn(): builtin.Result(i32, Code) {{ return high()?; }};
{})",
                                      impl),
                          sema::error::MISSING_IMPL_METHOD));
}

TEST_CASE("only a function in the type's body meets a requirement (#882)") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const size = fn(&self): usize; };
        const F = struct { x: i32, pub const size: usize = 4; };
        impl W for F {}
)",
                          sema::error::MISSING_IMPL_METHOD));

    // Writing it in both places is still a duplicate
    CHECK(helpers::raised(R"(
        const W = interface { pub const size = fn(&self): usize; };
        const F = struct { x: i32, pub const size = fn(&self): usize { return 4; }; };
        impl W for F { pub const size = fn(&self): usize { return 4; }; }
)",
                          sema::error::DUPLICATE_MEMBER));
}

TEST_CASE(
    "A requirement that names `@This()` is compared with the implementing type in its place") {
    const auto [asked, given]{GENERATE(table<std::string_view, std::string_view>({
        {"fn(&self): @This()", "fn(&self): i32 { return self.x; }"},
        {"fn(&self): ^@This()", "fn(&self): ^i32 { return ^self.x; }"},
        {"fn(&self): R(@This())", "fn(&self): F { return *self; }"},
        {"fn(&self): R(@This())", "fn(&self): R(i32) { return .{ .ok = self.x }; }"},
        {"fn(&self, other: @This()): i32", "fn(&self, other: i32): i32 { return self.x + other; }"},
        {"fn(&self, other: &@This()): N", "fn(&self, other: &i32): i32 { return self.x + other; }"},
    }))};
    CAPTURE(asked, given);
    CHECK(helpers::raised(
        fmt::format(
            "const R = fn(comptime T: type): type {{ return union(enum) {{ ok: T, err: void }}; "
            "}};\nconst W = interface {{ const N: type; pub const get = {}; }};\n"
            "const F = struct {{ x: i32 }};\n"
            "impl W for F {{ const N = i32; pub const get = {}; }}\n",
            asked,
            given),
        sema::error::IMPL_SIGNATURE_MISMATCH));
}

TEST_CASE("A type keeps a method of its own beside an impl's that returns another type") {
    helpers::expect_accepted(R"(
        const R = fn(comptime T: type): type { return union(enum) { ok: T, err: void }; };
        const Dup = interface { pub const dup = fn(&self): R(@This()); };
        const F = struct { x: i32, pub const dup = fn(&self): F { return .{ .x = self.x }; }; };
        impl Dup for F { pub const dup = fn(&self): R(F) { return .{ .ok = self.dup() }; }; }
        const Box = fn(comptime T: type): type {
            return struct { v: T, pub const dup = fn(&self): Box(T) { return .{ .v = self.v }; }; };
        };
        impl(T: type) Dup for Box(T) {
            pub const dup = fn(&self): R(Box(T)) { return .{ .ok = self.dup() }; };
        }
        const again = fn(comptime T: type, x: &T): R(T) where T: Dup { return x.dup(); };
        pub const main = fn(): i32 {
            let f: F = .{ .x = 1 };
            let b: Box(i32) = .{ .v = 3 };
            _ = again(F, &f);
            _ = again(Box(i32), &b);
            return f.dup().x + b.dup().v;
        };
)");
}

TEST_CASE("an impl's bare names reach the target's members, keeping their visibility") {
    // A name neither the impl nor its target declares is still undeclared
    CHECK(helpers::raised(R"(
        const S = struct { x: i32, const twice = fn(v: i32): i32 { return v * 2; }; };
        impl S { pub const g = fn(&self): i32 { return nope(self.x); }; }
        const use = fn(s: S): i32 { return s.g(); };
)",
                          sema::error::UNDECLARED_IDENTIFIER));

    // A member without `pub` is only read from the module declaring the type
    constexpr std::string_view other{R"(
        pub const S = struct { pub x: i32, const hidden = fn(v: i32): i32 { return v; }; };
    )"};
    CHECK(raised_with_import(R"(
        import "other.gh" as other;
        const I = interface { pub const f = fn(&self): i32; };
        impl I for other.S { pub const f = fn(&self): i32 { return hidden(self.x); }; }
        const use = fn(s: other.S): i32 { return s.f(); };
)",
                             other,
                             sema::error::ILLEGAL_PRIVATE_ACCESS));
}

TEST_CASE("an impl asking for more access than its requirement is reported") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const read = fn(&self): i32; };
        const F = struct { x: i32 };
        impl W for F { pub const read = fn(&mut self): i32 { self.x += 1; return self.x; }; }
)",
                          sema::error::IMPL_SELF_MISMATCH));
    CHECK(helpers::raised(R"(
        const W = interface { pub const read = fn(^self): i32; };
        const F = struct { x: i32 };
        impl W for F { pub const read = fn(^mut self): i32 { return 0; }; }
)",
                          sema::error::IMPL_SELF_MISMATCH));
    CHECK(helpers::raised(R"(
        const W = interface { pub const read = fn(&self): i32; };
        const F = struct { x: i32 };
        impl W for F { pub const read = fn(^self): i32 { return 0; }; }
)",
                          sema::error::IMPL_SELF_MISMATCH));
}

TEST_CASE("a wrong return type is reported") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const size = fn(&self): usize; };
        const F = struct { x: i32 };
        impl W for F { pub const size = fn(&self): bool { return true; }; }
)",
                          sema::error::IMPL_SIGNATURE_MISMATCH));
}

TEST_CASE("a stray member in a trait impl is reported") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const write = fn(&mut self): void; };
        const F = struct { x: i32 };
        impl W for F {
            pub const write = fn(&mut self): void {};
            pub const extra = fn(&self): void {};
        }
)",
                          sema::error::UNKNOWN_IMPL_MEMBER));
}

TEST_CASE("the orphan rule rejects an inherent impl on a foreign type") {
    CHECK(raised_with_import(R"(import "other.gh" as other;
impl other.Foreign { pub const f = fn(&self): void {}; }
)",
                             "pub const Foreign = struct { x: i32 };",
                             sema::error::ORPHAN_IMPL));
}

TEST_CASE("two trait impls for the same (I, T) pair are a duplicate") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const f = fn(&self): void; };
        const F = struct { x: i32 };
        impl W for F { pub const f = fn(&self): void {}; }
        impl W for F { pub const f = fn(&self): void {}; }
)",
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE("@implements evaluates to the right comptime bool") {
    helpers::expect_accepted(R"(
        const W = interface { pub const f = fn(&self): void; };
        const Yes = struct { x: i32 };
        const No = struct { y: i32 };
        impl W for Yes { pub const f = fn(&self): void {}; }

        const check = fn(): void {
            if comptime (!@implements(Yes, W)) { @compileError("Yes should implement W"); }
            if comptime (@implements(No, W)) { @compileError("No must not implement W"); }
            if comptime (@implements(i32, W)) { @compileError("i32 must not implement W"); }
        };
)");
}

TEST_CASE("@implements also accepts a value as its first argument") {
    helpers::expect_accepted(R"(
        const W = interface { pub const f = fn(&self): void; };
        const Yes = struct { x: i32 };
        impl W for Yes { pub const f = fn(&self): void {}; }
        const check = fn(y: Yes): void {
            if comptime (!@implements(y, W)) { @compileError("value form should agree"); }
        };
)");
}

TEST_CASE("an interface cannot be stored by value") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const f = fn(&self): void; };
        let mut w: W = undefined;
)",
                          sema::error::INTERFACE_NOT_A_VALUE));
}

TEST_CASE("an interface cannot be a field, parameter, return, or element type by value") {
    const auto* iface{"const W = interface { pub const f = fn(&self): void; };"};
    const auto  use{GENERATE(as<std::string_view>{},
                             "const S = struct { w: W };",
                             "const U = union(enum) { w: W, n: i32 };",
                             "const g = fn(w: W): void { _ = w; };",
                             "const g = fn(): W { return undefined; };",
                             "const g = fn(ws: []W): void { _ = ws; };")};
    CHECK(helpers::raised(fmt::format("{}\n{}", iface, use), sema::error::INTERFACE_NOT_A_VALUE));
}

TEST_CASE("an inherent impl method is callable on an instance") {
    helpers::expect_accepted(R"(
        const P = struct { x: i32, y: i32 };
        impl P {
            pub const sum = fn(&self): i32 { return self.x + self.y; };
        }
        const go = fn(p: &P): i32 { return p.sum(); };
)");
}

TEST_CASE("an inherent impl member may not shadow a native member or another impl member") {
    CHECK(helpers::raised(R"(
        const P = struct { x: i32, const m = fn(&self): i32 { return self.x; }; };
        impl P { pub const m = fn(&self): i32 { return 0; }; }
)",
                          sema::error::DUPLICATE_MEMBER));

    CHECK(helpers::raised(R"(
        const P = struct { x: i32 };
        impl P { pub const m = fn(&self): i32 { return 1; }; }
        impl P { pub const m = fn(&self): i32 { return 2; }; }
)",
                          sema::error::DUPLICATE_MEMBER));
}

TEST_CASE("a default method resolves on the implementing type") {
    helpers::expect_accepted(R"(
        const It = interface {
            pub const next = fn(&mut self): i32;
            pub const twice = fn(&mut self): i32 { return self.next() + self.next(); };
        };
        const Src = struct { v: i32 };
        impl It for Src { pub const next = fn(&mut self): i32 { return self.v; }; }
        const run = fn(s: &mut Src): i32 { return s.twice(); };
)");
}

TEST_CASE("an `impl I` parameter accepts a conforming argument and rejects a non-conforming one") {
    helpers::expect_accepted(R"(
        const W = interface { pub const write = fn(&self, n: i32): i32; };
        const File = struct { fd: i32 };
        impl W for File { pub const write = fn(&self, n: i32): i32 { return self.fd + n; }; }
        const dump = fn(w: &impl W, n: i32): i32 { return w.write(n); };
        const go = fn(f: &File): i32 { return dump(f, 3); };
)");

    CHECK(helpers::raised(R"(
        const W = interface { pub const write = fn(&self): void; };
        const Nope = struct { x: i32 };
        const dump = fn(w: &impl W): void { w.write(); };
        const go = fn(n: &Nope): void { dump(n); };
)",
                          sema::error::UNSATISFIED_BOUND));
}

TEST_CASE("a static `var` is allowed inside a trait impl") {
    helpers::expect_accepted(R"(
        const W = interface { pub const write = fn(&mut self): void; };
        const F = struct { x: i32 };
        impl W for F {
            let mut calls: i32 = 0;
            pub const write = fn(&mut self): void {};
        }
)");
}

TEST_CASE("an `impl (A + B)` bound with a shared associated item is rejected") {
    CHECK(helpers::raised(R"(
        const A = interface { Item: type; pub const a = fn(&self): void; };
        const B = interface { Item: type; pub const b = fn(&self): void; };
        const use = fn(x: &impl (A + B)): void { x.a(); };
)",
                          sema::error::CONFLICTING_ASSOC));
}

TEST_CASE("an `impl (A + B)` parameter requires both interfaces") {
    helpers::expect_accepted(R"(
        const R = interface { pub const rd = fn(&self): i32; };
        const W = interface { pub const wr = fn(&self): i32; };
        const Dev = struct { a: i32, b: i32 };
        impl R for Dev { pub const rd = fn(&self): i32 { return self.a; }; }
        impl W for Dev { pub const wr = fn(&self): i32 { return self.b; }; }
        const tee = fn(x: &impl (R + W)): i32 { return x.rd() + x.wr(); };
        const go = fn(d: &Dev): i32 { return tee(d); };
)");

    CHECK(helpers::raised(R"(
        const R = interface { pub const rd = fn(&self): i32; };
        const W = interface { pub const wr = fn(&self): i32; };
        const HalfDev = struct { a: i32 };
        impl R for HalfDev { pub const rd = fn(&self): i32 { return self.a; }; }
        const tee = fn(x: &impl (R + W)): i32 { return x.rd(); };
        const go = fn(d: &HalfDev): i32 { return tee(d); };
)",
                          sema::error::UNSATISFIED_BOUND));
}

TEST_CASE("a parameterized inherent impl expands for each concrete instantiation") {
    helpers::expect_accepted(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Box(T) {
            pub const get = fn(&self): T { return self.v; };
        }
        const use = fn(): i32 {
            let mut b: Box(i32) = .{ .v = 7 };
            return b.get();
        };
)");
}

TEST_CASE("a parameterized trait impl over a local ctor conforms and its method is callable") {
    helpers::expect_accepted(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Show for Box(T) {
            pub const show = fn(&self): i32 { return self.v; };
        }
        const use = fn(): i32 {
            let mut b: Box(i32) = .{ .v = 5 };
            return b.show();
        };
)");
}

TEST_CASE("a parameterized impl anchored on neither its ctor nor its interface is an orphan") {
    CHECK(raised_with_import(
        R"(
        import "other.gh" as other;
        impl(T: type) other.Bag(T) { pub const peek = fn(&self): T { return self.v; }; }
)",
        R"(pub const Bag = fn(comptime T: type): type { return struct { v: T }; };)",
        sema::error::ORPHAN_IMPL));
}

TEST_CASE("a parameterized impl with several type params conforms per instantiation") {
    helpers::expect_accepted(R"(
        const Both = interface {
            pub const lhs = fn(&self): i32;
            pub const rhs = fn(&self): i32;
        };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        impl(A: type, B: type) Both for Pair(A, B) {
            pub const lhs = fn(&self): i32 { return self.a; };
            pub const rhs = fn(&self): i32 { return self.b; };
        }
        const use = fn(): i32 {
            let mut p: Pair(i32, i32) = .{ .a = 1, .b = 2 };
            return p.lhs() + p.rhs();
        };
)");
}

TEST_CASE("a `comptime` parameterized-impl param resolves as a value and an array dimension") {
    helpers::expect_accepted(R"(
        const Buf = fn(comptime cap: usize): type { return struct { head: i32 }; };
        impl(comptime n: usize) Buf(n) {
            pub const cap = fn(&self): usize { return n; };
            pub const scratch = fn(&self): i32 {
                let mut tmp: [n]i32 = undefined;
                let first: i32 = tmp[0];
                return first - first + self.head + @intCast(i32, n / 2);
            };
        }
        const use = fn(): i32 {
            let mut b: Buf(8) = .{ .head = 1 };
            return @intCast(i32, b.cap()) + b.scratch();
        };
)");
}

TEST_CASE("a parameterized impl may target a ctor through its aliases") {
    const auto target{
        GENERATE(Catch::Generators::as<std::string_view>{}, "alias.Bag", "alias.Again")};
    helpers::expect_accepted(
        fmt::format(R"(
        import "alias.gh" as alias;
        const Named = interface {{ pub const label = fn(&self): i32; }};
        impl(T: type) Named for {}(T) {{
            pub const label = fn(&self): i32 {{ return self.v; }};
        }}
        const use = fn(): i32 {{
            let mut b: alias.Bag(i32) = .{{ .v = 7 }};
            return b.label();
        }};
)",
                    target),
        helpers::make_vector<helpers::mock_file>(
            helpers::mock_file{
                .path = "bag.gh",
                .source =
                    "pub const Bag = fn(comptime T: type): type { return struct { pub v: i32 }; };",
            },
            helpers::mock_file{
                .path = "alias.gh",
                .source =
                    "import \"bag.gh\" as bag;\npub const Bag = bag.Bag;\npub const Again = Bag;",
            }));
}

TEST_CASE("`&dyn I` is a legal parameter type") {
    helpers::expect_accepted(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const use = fn(x: &dyn W): void { _ = x; };
)");
}

TEST_CASE("`^mut dyn I` is a legal field type") {
    helpers::expect_accepted(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const Holder = struct { w: ^mut dyn W };
)");
}

TEST_CASE("a bare `dyn I` is rejected as unsized") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const use = fn(x: dyn W): void { _ = x; };
)",
                          sema::error::ILLEGAL_UNSIZED_TYPE));
}

TEST_CASE("a `[]dyn I` slice element is rejected as unsized") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const use = fn(xs: []dyn W): void { _ = xs; };
)",
                          sema::error::ILLEGAL_UNSIZED_TYPE));
}

TEST_CASE("a bare `dyn I` may be aliased and then indirected") {
    helpers::expect_accepted(R"(
        const W = interface { Out: type; pub const wr = fn(&mut self): Out; };
        const Bound = dyn W(Out = i32);
        const a = fn(x: &mut Bound): i32 { return x.wr(); };
        const b = fn(x: ^mut Bound): i32 { return x.wr(); };
        const c = fn(x: &Bound): void { _ = x; };
)");
}

TEST_CASE("an aliased bare `dyn I` is still unsized by value") {
    const auto* prelude{R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const Bound = dyn W;
)"};
    const auto  use{GENERATE(as<std::string_view>{},
                             "const S = struct { w: Bound };",
                             "const g = fn(w: Bound): void { _ = w; };",
                             "const g = fn(w: &Bound): Bound { return undefined; };",
                             "const g = fn(): void { let mut w: Bound = undefined; _ = w; };",
                             "const g = fn(ws: []Bound): void { _ = ws; };")};
    CHECK(helpers::raised(fmt::format("{}\n{}", prelude, use), sema::error::ILLEGAL_UNSIZED_TYPE));
}

TEST_CASE("`dyn` on a non-interface is a type error") {
    CHECK(helpers::raised(R"(
        const S = struct { x: i32 };
        const use = fn(x: &dyn S): void { _ = x; };
)",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("`&dyn I` binds an associated type with the call-like form") {
    helpers::expect_accepted(R"(
        const Iter = interface { Item: type; pub const next = fn(&mut self): Item; };
        const use = fn(it: &mut dyn Iter(Item = u8)): void { _ = it; };
)");
}

TEST_CASE("`&dyn I` with an unbound, undefaulted associated type is rejected") {
    CHECK(helpers::raised(R"(
        const Iter = interface { Item: type; pub const next = fn(&mut self): Item; };
        const use = fn(it: &mut dyn Iter): void { _ = it; };
)",
                          sema::error::DYN_UNBOUND_ASSOC));
}

TEST_CASE("`&dyn I` accepts a defaulted associated type without a binding") {
    helpers::expect_accepted(R"(
        const Iter = interface { Item: type = u8; pub const next = fn(&mut self): Item; };
        const use = fn(it: &mut dyn Iter): void { _ = it; };
)");
}

TEST_CASE("binding an associated type the interface does not declare is rejected") {
    CHECK(helpers::raised(R"(
        const Iter = interface { Item: type = u8; pub const next = fn(&mut self): Item; };
        const use = fn(it: &mut dyn Iter(Key = u8)): void { _ = it; };
)",
                          sema::error::DYN_UNBOUND_ASSOC));
}

TEST_CASE("a by-value-`self` method makes an interface not `dyn`-safe") {
    CHECK(helpers::raised(R"(
        const Consume = interface { pub const take = fn(self): i32; };
        const use = fn(x: &dyn Consume): void { _ = x; };
)",
                          sema::error::DYN_BY_VALUE_SELF));
}

TEST_CASE("a method call resolves through a `&dyn I` receiver") {
    helpers::expect_accepted(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const use = fn(w: &dyn W): i32 { return w.wr(); };
)");
}

TEST_CASE("`&mut T` coerces to a `&mut dyn I` parameter") {
    helpers::expect_accepted(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const File = struct { fd: i32 };
        impl W for File { pub const wr = fn(&self): i32 { return self.fd; }; }
        const sink = fn(w: &dyn W): i32 { return w.wr(); };
        const use = fn(): i32 { let mut f = File{ .fd = 7 }; return sink(&f); };
)");
}

TEST_CASE("`&dyn I(A = x, B = y)` binds multiple associated types") {
    helpers::expect_accepted(R"(
        const Map = interface {
            Key: type;
            Value: type;
            pub const at = fn(&self, k: Key): Value;
        };
        const use = fn(m: &dyn Map(Key = []u8, Value = i32)): void { _ = m; };
)");
}

TEST_CASE("`&dyn A` is not assignable to `&dyn B`") {
    CHECK(checker_raised(R"(
        const A = interface { pub const a = fn(&self): i32; };
        const B = interface { pub const b = fn(&self): i32; };
        const use = fn(x: &dyn A): void { let mut y: &dyn B = x; _ = y; };
)",
                         sema::error::TYPE_MISMATCH));
}

TEST_CASE("`&dyn I` with different associated-type bindings are distinct types") {
    CHECK(checker_raised(R"(
        const I = interface { Out: type; pub const get = fn(&self): Out; };
        const use = fn(x: &dyn I(Out = i32)): void { let mut y: &dyn I(Out = u8) = x; _ = y; };
)",
                         sema::error::TYPE_MISMATCH));
}

TEST_CASE("a method absent from the interface is not callable through `&dyn I`") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const use = fn(w: &dyn W): i32 { return w.flush(); };
)",
                          sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("a sealed method is not callable through `&dyn I` from another module") {
    CHECK(raised_with_import(
        R"(
        import "other.gh" as m;
        const use = fn(x: &dyn m.Sealed): i32 { return x.hidden(); };
)",
        R"(pub const Sealed = interface {
               pub const shown = fn(&self): i32;
               const hidden = fn(&self): i32;
           };)",
        sema::error::SEALED_METHOD));
}

TEST_CASE("`&dyn I` binding an associated type twice keeps the last binding valid") {
    helpers::expect_accepted(R"(
        const Src = interface { Item: type; pub const get = fn(&self): Item; };
        const use = fn(s: &dyn Src(Item = i32)): i32 { return s.get(); };
)");
}

TEST_CASE("`@This()` behind a reference stays `dyn`-safe") {
    helpers::expect_accepted(R"(
        const Chain = interface { pub const next = fn(&self): &@This(); };
        const use = fn(c: &dyn Chain): void { _ = c; };
)");
}

TEST_CASE("an interface method may take and return a `dyn` view of its own interface") {
    helpers::expect_accepted(R"(
        const Shape = interface {
            pub const area = fn(&self): i32;
            pub const bigger = fn(&self, other: &dyn Shape): bool;
            pub const pick = fn(&self, other: ^mut dyn Shape): ^mut dyn Shape;
        };
        const use = fn(a: &dyn Shape, b: &dyn Shape): bool { return a.bigger(b); };
)");
}

TEST_CASE("a `dyn` view of its own interface binds an associated type") {
    helpers::expect_accepted(R"(
        const Src = interface {
            Item: type;
            pub const get = fn(&self): Item;
            pub const zip = fn(&self, other: &dyn Src(Item = Item)): Item;
        };
        const use = fn(a: &dyn Src(Item = i32), b: &dyn Src(Item = i32)): i32 {
            return a.zip(b);
        };
)");
}

TEST_CASE("two interfaces may name each other through `dyn` views") {
    helpers::expect_accepted(R"(
        const Node = interface { pub const visit = fn(&self, v: &mut dyn Visitor): void; };
        const Visitor = interface { pub const enter = fn(&mut self, n: &dyn Node): void; };
        const use = fn(n: &dyn Node, v: &mut dyn Visitor): void { n.visit(v); };
)");
}

TEST_CASE("an interface still cannot hold itself by value") {
    CHECK(helpers::raised(R"(
        const I = interface { pub const eq = fn(&self, other: dyn I): bool; };
)",
                          sema::error::ILLEGAL_UNSIZED_TYPE));
    CHECK(helpers::raised(R"(
        const I = interface { pub const eq = fn(&self, other: I): bool; };
)",
                          sema::error::INTERFACE_NOT_A_VALUE));
}

TEST_CASE("a `dyn` view of its own interface is still checked for `dyn`-safety") {
    CHECK(helpers::raised(R"(
        const I = interface {
            pub const eq = fn(&self, other: &dyn I): bool;
            pub const take = fn(self): i32;
        };
)",
                          sema::error::DYN_BY_VALUE_SELF));
}

TEST_CASE("a `dyn` fat pointer cannot appear in an extern aggregate field") {
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const S = extern struct { w: ^dyn W, n: i32 };
)",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const U = extern union { w: &dyn W, n: i32 };
)",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(helpers::raised(R"(
        const W = interface { pub const wr = fn(&self): i32; };
        const S = extern packed struct { w: ^^dyn W };
)",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
}

TEST_CASE("a reference nested inside an extern struct field is rejected") {
    CHECK(helpers::raised("const S = extern struct { p: ^&i32 };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(helpers::raised("const S = extern struct { f: ^fn(x: &i32): void };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
}

TEST_CASE("a raw pointer field in an extern struct is still fine") {
    helpers::expect_accepted("const S = extern struct { p: ^i32, q: ^^u8 };");
}

TEST_CASE("a trait can be implemented for a primitive type in the trait's declaring module") {
    helpers::expect_accepted(R"(
        const Formattable = interface {
            pub const format = fn(&self): i32;
        };
        impl Formattable for i32 {
            pub const format = fn(&self): i32 { return *self * 2; };
        }
        const test_fn = fn(val: i32): i32 {
            return val.format();
        };
    )");
}

TEST_CASE("the orphan rule rejects an inherent impl on a primitive type") {
    CHECK(helpers::raised(R"(
        impl i32 {
            pub const double = fn(&self): i32 { return *self * 2; };
        }
    )",
                          sema::error::ORPHAN_IMPL));
}

TEST_CASE("an interface's requirements must be implemented too") {
    SECTION("Both impls are accepted") {
        helpers::expect_accepted(R"(
            const Named = interface { pub const name = fn(&self): i32; };
            const Greeter = interface : Named { pub const greet = fn(&self): i32; };
            const P = struct { id: i32 };
            impl Named for P { pub const name = fn(&self): i32 { return self.id; }; }
            impl Greeter for P { pub const greet = fn(&self): i32 { return self.name() + 1; }; }
            pub const main = fn(): i32 { return (P{ .id = 1 }).greet(); };
        )");
    }

    SECTION("A missing required impl is reported at the impl, noting the requirement") {
        const auto found{helpers::analysis_diagnostics(R"(
const Named = interface { pub const name = fn(&self): i32; };
const Greeter = interface : Named { pub const greet = fn(&self): i32; };
const P = struct { id: i32 };
impl Greeter for P { pub const greet = fn(&self): i32 { return self.id; }; }
pub const main = fn(): i32 { return (P{ .id = 1 }).greet(); };
)")};
        const auto at{std::ranges::find_if(found.errors, [](const auto& d) {
            return d.get_error() == sema::error::MISSING_REQUIRED_IMPL;
        })};
        REQUIRE(at != found.errors.end());
        CHECK(at->get_error() == sema::error::MISSING_REQUIRED_IMPL);
        REQUIRE(at->get_notes().size() == 1);
        CHECK(at->get_notes()[0].text == "`Greeter` requires `Named` here");
        REQUIRE(at->get_notes()[0].at);
        CHECK(at->get_notes()[0].at->span.start.line == 2);
    }

    SECTION("A primitive meets a comparison requirement without an impl") {
        helpers::expect_accepted(R"(
            const Hashy = interface : builtin.Equatable { pub const h = fn(&self): u64; };
            impl Hashy for u32 { pub const h = fn(&self): u64 { return *self; }; }
            pub const main = fn(): i32 { return @intCast((5u32).h()); };
        )");
    }

    SECTION("A primitive with the impl satisfies a bound on the interface") {
        helpers::expect_accepted(R"(
            const Hashy = interface : builtin.Equatable { pub const h = fn(&self): u64; };
            impl Hashy for u32 { pub const h = fn(&self): u64 { return *self; }; }
            const twice = fn(x: auto): u64 where @TypeOf(x): Hashy { return x.h() * 2; };
            comptime { @assert(@implements(u32, Hashy)); }
            pub const main = fn(): i32 { return @intCast(twice(5u32)); };
        )");
    }

    SECTION("A float still lacks `Equatable`") {
        CHECK(checker_raised(R"(
            const Hashy = interface : builtin.Equatable { pub const h = fn(&self): u64; };
            impl Hashy for f64 { pub const h = fn(&self): u64 { return 0; }; }
            pub const main = fn(): i32 { return 0; };
        )",
                             sema::error::MISSING_REQUIRED_IMPL));
    }

    SECTION("Every interface in `A + B` is required") {
        CHECK(checker_raised(R"(
            const A = interface { pub const a = fn(&self): i32; };
            const B = interface { pub const b = fn(&self): i32; };
            const C = interface : A + B { pub const c = fn(&self): i32; };
            const P = struct { id: i32 };
            impl A for P { pub const a = fn(&self): i32 { return 1; }; }
            impl C for P { pub const c = fn(&self): i32 { return 3; }; }
            pub const main = fn(): i32 { return (P{ .id = 1 }).c(); };
        )",
                             sema::error::MISSING_REQUIRED_IMPL));
    }
}

TEST_CASE("an interface can only require interfaces") {
    CHECK(checker_raised(R"(
        const I = interface : i32 { pub const f = fn(&self): i32; };
        const P = struct { id: i32 };
        impl I for P { pub const f = fn(&self): i32 { return self.id; }; }
        pub const main = fn(): i32 { return (P{ .id = 1 }).f(); };
    )",
                         sema::error::TYPE_MISMATCH));
}

TEST_CASE("an interface requiring itself is a cycle") {
    CHECK(checker_raised(R"(
        const A = interface : B { pub const a = fn(&self): i32; };
        const B = interface : A { pub const b = fn(&self): i32; };
        const P = struct { id: i32 };
        impl A for P { pub const a = fn(&self): i32 { return 1; }; }
        impl B for P { pub const b = fn(&self): i32 { return 2; }; }
        pub const main = fn(): i32 { return (P{ .id = 1 }).a(); };
    )",
                         sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("@implements and `impl I` bounds include an interface's requirements") {
    helpers::expect_accepted(R"(
        const Named = interface { pub const name = fn(&self): i32; };
        const Greeter = interface : Named { pub const greet = fn(&self): i32; };
        const Both = struct { id: i32 };
        const OnlyNamed = struct { id: i32 };
        impl Named for Both { pub const name = fn(&self): i32 { return self.id; }; }
        impl Greeter for Both { pub const greet = fn(&self): i32 { return 0; }; }
        impl Named for OnlyNamed { pub const name = fn(&self): i32 { return self.id; }; }

        // A bound on `Greeter` may use what `Named` gives
        const name_of = fn(x: impl Greeter): i32 { return x.name(); };

        pub const main = fn(): i32 {
            if comptime (!@implements(Both, Greeter)) { @compileError("Both implements Greeter"); }
            if comptime (@implements(OnlyNamed, Greeter)) { @compileError("OnlyNamed doesn't"); }
            return name_of(Both{ .id = 3 });
        };
    )");
}

TEST_CASE("`impl I(Name = T)` bounds a parameter's associated type") {
    constexpr std::string_view prelude{R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Ints = struct { v: i32 };
        impl Src for Ints {
            const Item = i32;
            pub const first = fn(&self): i32 { return self.v; };
        }
        const Bytes = struct { v: u8 };
        impl Src for Bytes {
            const Item = u8;
            pub const first = fn(&self): u8 { return self.v; };
        }
    )"};

    helpers::expect_accepted(fmt::format(R"({}
        const take = fn(s: &impl Src(Item = i32)): i32 {{ return s.first(); }};
        const go = fn(x: &Ints): i32 {{ return take(x); }};
    )",
                                         prelude));

    const auto found{helpers::analysis_diagnostics(fmt::format(R"({}
        const take = fn(s: &impl Src(Item = i32)): i32 {{ return s.first(); }};
        const go = fn(x: &Bytes): i32 {{ return take(x); }};
    )",
                                                               prelude))};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
    CHECK(found.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
}

TEST_CASE("`where T: I(Name = T)` bounds a type parameter's associated type") {
    constexpr std::string_view prelude{R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Ints = struct { v: i32 };
        impl Src for Ints {
            const Item = i32;
            pub const first = fn(&self): i32 { return self.v; };
        }
        const take = fn(comptime T: type, s: &T): i32 where T: Src(Item = i32) {
            return s.first();
        };
    )"};

    helpers::expect_accepted(fmt::format(R"({}
        const go = fn(x: &Ints): i32 {{ return take(Ints, x); }};
    )",
                                         prelude));
    CHECK(helpers::raised(fmt::format(R"({}
        const Bytes = struct {{ v: u8 }};
        impl Src for Bytes {{
            const Item = u8;
            pub const first = fn(&self): u8 {{ return self.v; }};
        }}
        const go = fn(x: &Bytes): i32 {{ return take(Bytes, x); }};
    )",
                                      prelude),
                          sema::error::UNMET_BOUND));
}

TEST_CASE("a bound with associated types names a real associated type of an interface") {
    CHECK(helpers::raised(R"(
        const Src = interface { Item: type; };
        const take = fn(s: &impl Src(Elem = i32)): void { _ = s; };
        const Box = struct { v: i32 };
        impl Src for Box { const Item = i32; }
        const go = fn(b: &Box): void { take(b); };
    )",
                          sema::error::DYN_UNBOUND_ASSOC));
}

TEST_CASE("an `impl` return type is checked against what the body returns") {
    helpers::expect_accepted(R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Ints = struct { v: i32 };
        impl Src for Ints {
            const Item = i32;
            pub const first = fn(&self): i32 { return self.v; };
        }
        const make = fn(): impl Src(Item = i32) { return Ints{ .v = 1 }; };
        const go = fn(): i32 { let x = make(); return x.first(); };
    )");

    CHECK(helpers::raised(R"(
        const Src = interface { pub const first = fn(&self): i32; };
        const make = fn(): impl Src { return 3; };
        const go = fn(): i32 { return make(); };
    )",
                          sema::error::UNSATISFIED_BOUND));

    const auto found{helpers::analysis_diagnostics(R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const Bytes = struct { v: u8 };
        impl Src for Bytes {
            const Item = u8;
            pub const first = fn(&self): u8 { return self.v; };
        }
        const make = fn(): impl Src(Item = i32) { return Bytes{ .v = 1 }; };
        const go = fn(): void { _ = make(); };
    )")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
}

TEST_CASE("a bounded body's stand-in meets the same bound with associated types") {
    helpers::expect_accepted(R"(
        const Src = interface { Item: type; pub const first = fn(&self): Item; };
        const inner = fn(s: &impl Src(Item = i32)): i32 { return s.first(); };
        const outer = fn(comptime T: type, s: &T): i32 where T: Src(Item = i32) {
            return inner(s);
        };
        const Ints = struct { v: i32 };
        impl Src for Ints {
            const Item = i32;
            pub const first = fn(&self): i32 { return self.v; };
        }
        const go = fn(x: &Ints): i32 { return outer(Ints, x); };
    )");
}

TEST_CASE("a struct an `impl I` parameter turns away is offered a derive, and a tuple isn't") {
    const auto found{helpers::analysis_diagnostics(R"(const Named = interface {
    pub const name = fn(&self): []u8 { return "x"; };
};
const Thing = struct {};
const show = fn(v: impl Named): []u8 { return v.name(); };
pub const s = show(Thing{});
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
    REQUIRE(found.errors[0].get_fixes().size() == 1);
    const auto& fix{found.errors[0].get_fixes()[0]};
    CHECK(fix.title == "Derive 'Named'");
    REQUIRE(fix.edits.size() == 1);
    CHECK(fix.edits[0].replacement == "@[derive(Named)] ");
    CHECK(fix.edits[0].span.start == source_location{3, 0});

    const auto tuple{helpers::analysis_diagnostics(R"(const Named = interface {
    pub const name = fn(&self): []u8 { return "x"; };
};
const show = fn(v: impl Named): []u8 { return v.name(); };
pub const s = show(.{ 1, true });
)")};
    REQUIRE(tuple.errors.size() == 1);
    CHECK(tuple.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
    CHECK(tuple.errors[0].get_fixes().empty());
}

TEST_CASE("A default isn't checked for a type whose own method takes its place") {
    constexpr std::string_view source{R"(
const I = interface {
    pub const f = fn(&self): i32 { @compileError("write your own"); };
};
)"};
    helpers::expect_accepted(std::string{source} + R"(
const A = struct { a: i32, pub const f = fn(&self): i32 { return self.a; }; };
impl I for A {}
)");
    CHECK(helpers::raised(std::string{source} + R"(
const A = struct { a: i32 };
impl I for A {}
)",
                          sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("`@cfg` in an interface decides what an impl must provide") {
    // The tests run for one target, so an arm is picked by what every one of them agrees on
    const auto* gate{
        GENERATE("@cfg (testing or !testing) {", "@cfg (testing and !testing) { } else {")};
    const auto source{[&](std::string_view interface_body, std::string_view impl_body) {
        return fmt::format(
            "const I = interface {{ pub const a = fn(&self): i32; {} }};\n"
            "const S = struct {{ v: i32 }};\n"
            "impl I for S {{ pub const a = fn(&self): i32 {{ return self.v; }}; {} }}\n"
            "pub const main = fn(): i32 {{ let s: S = .{{ .v = 1 }}; return s.a(); }};\n",
            interface_body,
            impl_body);
    }};
    constexpr std::string_view wanted{"pub const b = fn(&self): i32;"};
    constexpr std::string_view given{"pub const b = fn(&self): i32 { return 2; };"};
    const auto                 taken{fmt::format("{} {} }}", gate, wanted)};
    const auto                 taken_impl{fmt::format("{} {} }}", gate, given)};
    constexpr std::string_view dropped{
        "@cfg (testing and !testing) { pub const b = fn(&self): i32; Gone: type; const G: i32; }"};
    CAPTURE(gate);

    helpers::expect_accepted(source(taken, given));
    helpers::expect_accepted(source(taken, taken_impl));
    CHECK(helpers::raised(source(taken, ""), sema::error::MISSING_IMPL_METHOD));
    helpers::expect_accepted(source(dropped, ""));
    helpers::expect_accepted(source(
        dropped, "@cfg (testing and !testing) { pub const b = fn(&self): i32 { return 2; }; }"));

    // A default that isn't there may name what isn't there either
    helpers::expect_accepted(source(
        "@cfg (testing and !testing) { pub const c = fn(&self): i32 { return missing(); }; }", ""));
    helpers::expect_accepted(source("@[cfg(testing and !testing)] pub const b = fn(&self): i32; "
                                    "@[cfg(testing and !testing)] Gone: type;",
                                    ""));

    const auto found{helpers::analysis_diagnostics(source(dropped, given))};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_error() == sema::error::UNKNOWN_IMPL_MEMBER);
    REQUIRE(found.errors.begin()->get_notes().size() == 1);
    CHECK(found.errors.begin()->get_notes().front().at);
}

TEST_CASE("`@cfg` gates the members of an inherent impl") {
    helpers::expect_accepted(R"(
const S = struct { v: i32 };
impl S {
    @cfg (testing or !testing) {
        pub const get = fn(&self): i32 { return self.v; };
    } else {
        pub const get = fn(&self): i32 { return missing; };
    }
}
pub const main = fn(): i32 { let s: S = .{ .v = 4 }; return s.get(); };
)");
}

TEST_CASE("A default that declares a type deriving its own interface is made for only so many") {
    const auto run{helpers::analyze_rejected(R"(
pub const main = fn(): i32 {
    const I = interface {
        pub const add = fn(&self): i32 { @[derive(I)] const R = struct {}; return 1; };
    };
    @[derive(I)] const S = struct {};
    let s = S{};
    return s.add();
};
)")};
    CHECK(run.codes() == std::vector{sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED});
}

TEST_CASE("An impl may not write through more than its interface gives it, nor give less") {
    const auto        codes{[](std::string_view required, std::string_view given) {
        return helpers::analyze_rejected(
                   fmt::format("const I = interface {{ pub const f = fn(&self{}; }};\n"
                               "const k: i32 = 3;\n"
                               "const S = struct {{ v: i32 }};\n"
                               "impl I for S {{ pub const f = fn(&self{} {{ return &k; }}; }}\n"
                               "pub const main = fn(): i32 {{ let s = S{{ .v = 1 }}; "
                               "let d: &dyn I = &s; _ = d; return 0; }};\n",
                               required,
                               given))
            .codes();
    }};
    const std::vector mismatch{sema::error::IMPL_SIGNATURE_MISMATCH};
    CHECK(codes("): &mut i32", "): &i32") == mismatch);
    CHECK(codes(", x: &i32): &i32", ", _: &mut i32): &i32") == mismatch);
    CHECK(codes(", x: []i32): &i32", ", _: []mut i32): &i32") == mismatch);
    CHECK(codes(", x: ^i32): &i32", ", _: ^mut i32): &i32") == mismatch);

    // The same inside an array, and behind another view
    CHECK(codes(", x: [1]^i32): &i32", ", _: [1]^mut i32): &i32") == mismatch);
    CHECK(codes(", x: &^i32): &i32", ", _: &^mut i32): &i32") == mismatch);
    // One could store a read-only pointer where the caller keeps one it writes through
    CHECK(codes(", x: &mut ^mut i32): &i32", ", _: &mut ^i32): &i32") == mismatch);
    // A `mut?` result may be written where its parameter may
    CHECK(codes(", x: &mut? i32): &mut? i32", ", _: &mut? i32): &i32") == mismatch);

    helpers::expect_accepted(R"(
const I = interface {
    pub const f = fn(&self, x: [1]^mut i32, y: &^mut i32): i32;
    pub const g = fn<'a>(&self, x: &'a mut? i32): &'a i32;
};
const S = struct { v: i32 };
impl I for S {
    pub const f = fn(&self, x: [1]^i32, y: &^i32): i32 { return *(x[0]) + *(*y); };
    pub const g = fn<'a>(&self, x: &'a mut? i32): &'a mut? i32 { return x; };
}
)");
    // One that asks for less, or gives more, does all the interface says
    helpers::expect_accepted(R"(
const I = interface { pub const f = fn(&mut self, x: &mut i32): &i32; };
const S = struct { v: i32 };
impl I for S { pub const f = fn(&mut self, x: &i32): &mut i32 { self.v = *x; return &mut self.v; }; }
pub const main = fn(): i32 {
    let mut s = S{ .v = 1 };
    let mut n: i32 = 4;
    let d: &mut dyn I = &mut s;
    return *d.f(&mut n);
};
)");
}

TEST_CASE("An impl that a probe gave up on is decided anew once it ends") {
    helpers::expect_accepted(R"(
const I = interface {};
impl(comptime n: usize) I for [n]u8 where (n == 0 or @implements([n - 1]u8, I)) {}
comptime {
    @assert(!@compiles({ _ = @implements([129]u8, I); }));
    @assert(@implements([64]u8, I));
}
)");
}

} // namespace ghoti::tests
