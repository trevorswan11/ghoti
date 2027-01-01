#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "sema/context.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(@[move_only] const Conn = struct { fd: i32 };
const Point = struct { x: i32, y: i32 };
const Show = interface { pub const show = fn(&self): i32; };
impl Show for Point { pub const show = fn(&self): i32 { return self.x; }; }
const shown = fn(comptime T: type, v: &T): i32 where T: Show { return v.show(); };
const take = fn(c: Conn): i32 { return c.fd; };
const some = fn(comptime T: type): T { return undefined; };
const Checked = fn(comptime T: type): type {
    if comptime (@sizeOf(T) > 4) { @compileError("too wide"); }
    return struct { value: T };
};
)"};

// A program whose compile-time block asserts `condition`, after the shared declarations
[[nodiscard]] auto asserting(std::string_view condition) -> std::string {
    return fmt::format("{}comptime {{ @assert({}); }}\n", PRELUDE, condition);
}

// A function that binds a move-only `c` and a `p`, then asserts `condition` at compile time
[[nodiscard]] auto asserting_in_body(std::string_view condition) -> std::string {
    return fmt::format("{}pub const f = fn(c: &Conn, p: Point): i32 {{\n"
                       "    comptime @assert({});\n    return c.fd + p.x;\n}};\n",
                       PRELUDE,
                       condition);
}

} // namespace

TEST_CASE("`@compiles` is true for code that compiles where it is written") {
    const auto block{GENERATE(as<std::string_view>{},
                              "{ }",
                              "{ let n: i32 = 1; _ = n + 2; }",
                              "{ let p: Point = .{ .x = 1, .y = 2 }; _ = shown(Point, &p); }",
                              "{ let c: Conn = .{ .fd = 1 }; _ = take(move c); }",
                              "{ let w: Checked(u8) = .{ .value = 1 }; _ = w.value; }")};
    CAPTURE(block);
    helpers::expect_accepted(asserting(fmt::format("@compiles({})", block)));
}

TEST_CASE("`@compiles` is false for code that doesn't, whatever kind of error it gives") {
    const auto block{
        GENERATE(as<std::string_view>{},
                 // a type error
                 "{ let n: i32 = \"text\"; _ = n; }",
                 // a missing member
                 "{ let p: Point = .{ .x = 1, .y = 2 }; _ = p.z; }",
                 // an unmet bound
                 "{ let n: i32 = 1; _ = shown(i32, &n); }",
                 // a move-only copy
                 "{ let c: Conn = .{ .fd = 1 }; let d = c; _ = take(move d) + take(move c); }",
                 // a reached `@compileError`
                 "{ let w: Checked(u64) = undefined; _ = &w; }",
                 // a name nothing declares
                 "{ _ = missing + 1; }")};
    CAPTURE(block);
    helpers::expect_accepted(asserting(fmt::format("!@compiles({})", block)));
}

TEST_CASE("`@compileErrors` gives each error's code in order, and nothing for code that compiles") {
    helpers::expect_accepted(asserting("@compileErrors({ let n: i32 = 1; _ = n; }).len == 0"));
    helpers::expect_accepted(std::string{PRELUDE} + R"(
comptime {
    const mismatch = @compileErrors({ let n: i32 = "text"; _ = n; });
    @assert(mismatch.len == 1 and mismatch[0] == .type_mismatch);

    const reached = @compileErrors({ let w: Checked(u64) = undefined; _ = &w; });
    @assert(reached.len == 1 and reached[0] == .compile_error_reached);

    const copied = @compileErrors({
        let c: Conn = .{ .fd = 1 };
        let d = c;
        _ = take(move d) + take(move c);
    });
    @assert(copied.len == 1 and copied[0] == .move_only_copy);

    const unmet = @compileErrors({ let n: i32 = 1; _ = shown(i32, &n); });
    @assert(unmet.len == 1 and unmet[0] == .unmet_bound);

    const several = @compileErrors({
        let n: i32 = "text";
        let p: Point = .{ .x = 1, .y = 2 };
        _ = p.z;
        _ = n;
    });
    @assert(several.len == 2);
    @assert(several[0] == .type_mismatch and several[1] == .undeclared_identifier);
}
)");
}

TEST_CASE("An error lowering finds in a probe's block is the probe's answer, before analysis's") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
comptime {
    const found = @compileErrors({
        _ = missing + 1;
        let n: i32 = "text";
        _ = n;
    });
    @assert(found.len == 2);
    @assert(found[0] == .undeclared_identifier and found[1] == .type_mismatch);
}
)");
}

TEST_CASE("A probe sees the names in scope, and what it binds, jumps to and writes is gone") {
    helpers::expect_accepted(asserting_in_body("@compiles({ _ = c.fd + p.x; })"));
    helpers::expect_accepted(asserting_in_body("!@compiles({ let d = *c; _ = take(move d); })"));
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const counted = fn(): usize {
    comptime let mut count: usize = 3;
    const fine = @compiles({
        let inner: i32 = 1;
        count += 10;
        _ = inner;
    });
    const again = @compiles({ let inner: bool = true; _ = inner; return 9; });
    // A name the first block declared is free again, and its store was put back
    let inner: usize = if (fine and again) 1 else 0;
    return inner + count;
};
comptime { @assert(counted() == 4); }
pub const main = fn(): i32 { return @intCast(counted()); };
)");
}

TEST_CASE("A probe's errors are no one's: the program compiles, and a real use reports them") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const broken = fn(n: auto): i32 { return n.nothing; };
const narrow = fn(comptime T: type, v: T): T { return v + "text"; };
comptime {
    @assert(!@compiles({ _ = broken(1); }));
    @assert(!@compiles({ _ = narrow(i32, 1); }));
    @assert(!@compiles({ let w: Checked(u64) = undefined; _ = &w; }));
}
pub const main = fn(): i32 { return 0; };
)");

    // The same declarations fail for real once real code reaches them
    helpers::expect_diagnostics(
        std::string{PRELUDE} + R"(
comptime { @assert(!@compiles({ let w: Checked(u64) = undefined; _ = &w; })); }
pub const main = fn(): i32 {
    let w: Checked(u64) = undefined;
    _ = &w;
    return 0;
};
)",
        sema::diagnostic{error::COMPILE_ERROR_REACHED, std::pair{8UZ, 48UZ}});
}

TEST_CASE("A probe counts the errors in the body of each function it reaches") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const deep = fn(n: auto): i32 { return shallow(n); };
const shallow = fn(n: auto): i32 { return n.nothing; };
const picky = fn(comptime T: type, v: T): usize {
    comptime { if (@sizeOf(T) > 4) { @compileError("too wide"); } }
    return @sizeOf(@TypeOf(v));
};
comptime {
    // The error two calls down is the one a direct call gives
    const through = @compileErrors({ _ = deep(1); });
    const direct = @compileErrors({ _ = shallow(1); });
    @assert(through.len == 1 and direct.len == 1 and through[0] == direct[0]);
    @assert(@compiles({ _ = picky(u8, 1); }));
    @assert(!@compiles({ _ = picky(u64, 1); }));
    // Asked again, a body the first probe reached answers the same
    @assert(!@compiles({ _ = deep(2); }));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A probe answers for each instance of a generic function and a type constructor") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const adds = fn(comptime T: type): bool {
    return @compiles({ _ = some(T) + some(T); });
};
const Wrapped = fn(comptime T: type): type {
    return struct {
        value: T,
        pub const SHOWS = @compiles({ let v = some(T); _ = shown(T, &v); });
    };
};
const describe = fn(v: auto): i32 {
    if comptime (@compiles({ _ = v.show(); })) { return v.show(); }
    return -1;
};
comptime {
    @assert(adds(i32) and adds(f64) and !adds(Point) and !adds(bool));
    @assert(Wrapped(Point).SHOWS and !Wrapped(i32).SHOWS);
}
pub const main = fn(): i32 {
    return describe(Point{ .x = 5, .y = 0 }) + describe(4);
};
)");
}

TEST_CASE("A probe is used in an `if comptime`, a `where` clause and a `const` initializer") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const ADDS_POINTS = @compiles({ _ = some(Point) + some(Point); });
const sum = fn(a: auto, b: @TypeOf(a)): @TypeOf(a) where (@compiles({ _ = a + b; })) {
    return a + b;
};
pub const main = fn(): i32 {
    if comptime (ADDS_POINTS) { @compileError("points don't add"); }
    return sum(1, 2);
};
)");
    helpers::expect_diagnostics(std::string{PRELUDE} + R"(
const sum = fn(a: auto, b: @TypeOf(a)): @TypeOf(a) where (@compiles({ _ = a + b; })) {
    return a + b;
};
pub const main = fn(): i32 {
    let p: Point = .{ .x = 1, .y = 2 };
    return sum(p, p).x;
};
)",
                                sema::diagnostic{error::UNMET_BOUND, std::pair{17UZ, 14UZ}});
}

TEST_CASE("A bounded body's probe is unchecked code, which each instance answers") {
    helpers::expect_accepted(std::string{PRELUDE} + R"(
const total = fn(comptime T: type, v: &T): i32 where T: Show {
    if comptime (@compiles({ _ = v.x + v.y; })) { return v.x + v.y; }
    return v.show();
};
pub const main = fn(): i32 {
    let p: Point = .{ .x = 1, .y = 2 };
    return total(Point, &p);
};
)");
}

TEST_CASE("A probe reports no warning, and a warning in its block is no error") {
    const auto found{helpers::analysis_diagnostics(R"(
pub const main = fn(): i32 {
    comptime @assert(@compiles({ let unused: i32 = 1; let mut still: i32 = 2; }));
    return 0;
};
)")};
    CHECK(found.errors.empty());
    CHECK(found.warnings.empty());
}

TEST_CASE("A probe emits no function for its block, nor for a body only it reaches") {
    const auto gir{helpers::analyzed_gir(R"(
const only_probed = fn(v: auto): i32 { return v + 1; };
const called = fn(v: auto): i32 { return v + 2; };
pub const main = fn(): i32 {
    const fine = @compiles({ _ = only_probed(1); });
    return if (fine) called(3) else 0;
};
)")};
    CHECK(gir.contains("called"));
    CHECK_FALSE(gir.contains("only_probed"));
}

TEST_CASE("`builtin.CompileError` has one variant for each code, in the compiler's order") {
    std::string checks;
    for (const auto code : magic_enum::enum_values<error>()) {
        checks += fmt::format("    @assert(@backingInt(builtin.CompileError.{}) == {});\n",
                              sema::compile_error_variant(code),
                              std::to_underlying(code));
    }
    helpers::expect_accepted(
        fmt::format("comptime {{\n{}    @assert(@typeInfo(builtin.CompileError).enum.fields.len "
                    "== {});\n}}\n",
                    checks,
                    magic_enum::enum_count<error>()));
}

TEST_CASE("A probe finds the same functions broken however it reaches them (#1712)") {
    const std::string_view probe{GENERATE("{ _ = measure(&odd); }",
                                          "{ _ = ^Box(u32, u8).go; }",
                                          "{ const f = made(u32, u8); _ = ^f; }")};
    CAPTURE(probe);
    helpers::expect_accepted(fmt::format(
        R"(const Shape = interface {{ pub const area = fn(&self): u8; }};
const Odd = fn(comptime T: type): type {{ return struct {{ side: T }}; }};
impl(T: type) Shape for Odd(T) {{ pub const area = fn(&self): u8 {{ return self.side; }}; }}
const measure = fn(s: &dyn Shape): u8 {{ return s.area(); }};
const Box = fn(comptime S: type, comptime T: type): type {{
    return struct {{ pub const go = fn(s: S): T {{ return s; }}; }};
}};
const made = fn(comptime S: type, comptime T: type): fn(s: S): T {{
    return fn(s: S): T {{ return s; }};
}};
pub const run = fn(): void {{
    let odd: Odd(u32) = .{{ .side = 1 }};
    _ = &odd;
    comptime @assert(!@compiles({0}));
    comptime @assert(!@compiles({0}));
}};
)",
        probe));
}

TEST_CASE("A function that reads its return address is checked whole in a `@compiles`") {
    helpers::expect_accepted("const pass = fn(at: usize): usize { return at; };"
                             "const from = fn(): usize { return pass(@returnAddress()); };"
                             "pub const none: [@compileErrors({ _ = from(); }).len]u8 = .{};");
}

} // namespace ghoti::tests
