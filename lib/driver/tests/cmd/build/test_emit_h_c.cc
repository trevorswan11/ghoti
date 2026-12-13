#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/object.hh"
#include "ghoti/c_compiler.h"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

// These build a header with `--emit-h`, compile C that includes it with a real C compiler, link
// that against the ghoti object, and run the result, so the header is held to what the object is

namespace ghoti::tests {

namespace {

using namespace std::chrono_literals;

[[nodiscard]] auto slurp(const std::filesystem::path& path) -> std::string {
    std::ifstream     in{path, std::ios::binary};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Compiles `source` as `language` (`cc` or `c++`) into `object`, showing the compiler's words on
// failure
auto compile_c(std::string_view             language,
               const std::filesystem::path& source,
               const std::filesystem::path& object) -> void {
    const auto               log{object.parent_path() / "compiler.log"};
    std::vector<std::string> argv{GHOTI_ZIG_EXE,
                                  std::string{language},
                                  "-Wall",
                                  "-Wextra",
                                  "-Werror",
                                  "-ffreestanding",
                                  "-fno-stack-protector",
                                  "-fno-builtin",
                                  "-fno-sanitize=undefined",
                                  "-Wno-unused-command-line-argument",
                                  "-fno-exceptions",
                                  "-I",
                                  source.parent_path().string(),
                                  "-c",
                                  source.string(),
                                  "-o",
                                  object.string()};
    // The first run of a fresh compiler install fills its caches, which takes a while
    const auto exit_code{spawn_child_logged(mock_argv{std::move(argv)}, log, 300s)};
    INFO(slurp(log));
    REQUIRE(exit_code == 0U);
}

// Runs C's `check`, which includes the header of `library`'s exports and links against them, and
// gives what it returned. The header is also compiled as C++ to show it reads as both
[[nodiscard]] auto run_c_against(std::string_view library,
                                 std::string_view check_body,
                                 std::string_view c_helpers = "") -> u32 {
    codegen::llvm_scope scope;
    tempdir             dir{"emit_h_c"};
    dir.write("lib.gh", library);
    std::ostringstream err;
    cmd::build_obj     lib_cmd{{.input_path  = dir.path / "lib.gh",
                                .output_path = dir.path / "lib.o",
                                .emit_h_path = dir.path / "api.h"},
                               err};
    const auto         built{lib_cmd.execute()};
    INFO(err.view());
    REQUIRE(built);
    INFO(slurp(dir.path / "api.h"));

    dir.write("check.c",
              std::string{"#include \"api.h\"\n\n"} + std::string{c_helpers} +
                  "\nint check(void) {\n" + std::string{check_body} + "\n    return 0;\n}\n");
    compile_c("cc", dir.path / "check.c", dir.path / "check.o");
    dir.write("reads.cpp", "#include \"api.h\"\n");
    compile_c("c++", dir.path / "reads.cpp", dir.path / "reads.o");

    dir.write("main.gh", R"(
extern const check: fn(): c_int;

pub const main = fn(): i32 {
    return check();
};
)");
    const auto     exe{dir.path / ("main" + std::string{codegen::get_default_output_extension(
                                                codegen::output_type::EXECUTABLE)})};
    cmd::build_exe exe_cmd{{.input_path    = dir.path / "main.gh",
                            .output_path   = exe,
                            .extra_objects = {dir.path / "check.o", dir.path / "lib.o"}},
                           err};
    const auto     linked{exe_cmd.execute()};
    INFO(err.view());
    REQUIRE(linked);
    return UNWRAP(spawn_child(mock_argv{exe.string()}));
}

} // namespace

TEST_CASE("C lays out the header's types as ghoti does") {
    CHECK(run_c_against(R"(
const Plain = extern struct { a: u8, b: u32, c: [3]u16 };
const Wire = extern packed struct { tag: u8, length: u32, inner: Plain };
const Either = extern packed union { bytes: [5]u8, word: u32 };
const Number = extern union { i: i64, f: f32 };
const Aligned = extern struct { a: u8, @[align(16)] b: u32, c: u8 };
const Flags = packed struct(u16) { lo: u8, hi: u8 };
const Kind = enum : u8 { one, two };
const Named = extern struct { name: [3:0]u8, kind: Kind, flags: Flags };

export const sizes = fn(out: ^mut [16]usize): void {
    *out = .{
        @sizeOf(Plain), @alignOf(Plain), @sizeOf(Wire), @alignOf(Wire),
        @sizeOf(Either), @alignOf(Either), @sizeOf(Number), @alignOf(Number),
        @sizeOf(Aligned), @alignOf(Aligned), @sizeOf(Flags), @alignOf(Flags),
        @sizeOf(Kind), @alignOf(Kind), @sizeOf(Named), @alignOf(Named),
    };
};

// Each is named by an export, so the header declares it
export const touch = fn(
    _a: ^Plain, _b: ^Wire, _c: ^Either, _d: ^Number, _e: ^Aligned, _f: Flags, _g: ^Named,
): void {};

export const offset_of_b = fn(a: ^Aligned): usize {
    return @intFromPtr(^a.b) - @intFromPtr(a);
};
)",
                        R"(
    size_t want[16];
    sizes(&want);
    const size_t have[16] = {
        sizeof(Plain), _Alignof(Plain), sizeof(Wire), _Alignof(Wire),
        sizeof(Either), _Alignof(Either), sizeof(Number), _Alignof(Number),
        sizeof(Aligned), _Alignof(Aligned), sizeof(Flags), _Alignof(Flags),
        sizeof(Kind), _Alignof(Kind), sizeof(Named), _Alignof(Named),
    };
    for (int i = 0; i < 16; ++i) {
        if (want[i] != have[i]) { return i + 1; }
    }
    Aligned aligned = {0};
    if (offset_of_b(&aligned) != offsetof(Aligned, b)) { return 100; }
)") == 0);
}

TEST_CASE("C calls the header's functions with values of every shape and gets them back") {
    CHECK(run_c_against(R"(
const Option = builtin.Option;
const Point = extern struct { x: i32, y: i32 };
const Big = extern struct { a: i64, b: i64, c: i64 };
const Kind = enum : c_int { low = -2, high = 9 };
const Visit = extern fn(p: ^Point, user: ^mut opaque): c_int;

export const add = fn(a: i32, b: i32): i32 { return a +% b; };
export const mirror = fn(p: Point): Point { return .{ .x = p.y, .y = p.x }; };
export const widen = fn(p: Point): Big { return .{ .a = p.x, .b = p.y, .c = 7 }; };
export const swap = fn(p: &mut Point): void {
    let x = p.x;
    p.x = p.y;
    p.y = x;
};
export const kind_of = fn(n: c_int): Kind { return if (n < 0) .low else .high; };
export const first_or = fn(p: Option(&Point), fallback: i32): i32 {
    return if (p) |point| point.x else fallback;
};
export const pick = fn(p: &Point, take: bool): Option(&Point) {
    return if (take) .some(p) else .none;
};
export const each = fn(points: ^Point, count: usize, visit: Visit, user: ^mut opaque): c_int {
    let mut seen: c_int = 0;
    let mut i: usize = 0;
    while (i < count) : (i += 1) {
        seen += visit(@ptrFromInt(^Point, @intFromPtr(points) + i * @sizeOf(Point)), user);
    }
    return seen;
};

export const sum = fn(bytes: []u8): u32 {
    let mut added: u32 = 0;
    for (bytes) |b| { added += b; }
    return added;
};
export const tail = fn(bytes: []mut u8): []mut u8 { return bytes[1..]; };
export const total = fn(values: [4]i32): i32 {
    return values[0] + values[1] + values[2] + values[3];
};
export const filled = fn(v: i32): [4]i32 { return .{ v, v + 1, v + 2, v + 3 }; };

export("lib_counter") let mut counter: i32 = 5;
export let primes: [3]u8 = .{ 2, 3, 5 };
)",
                        R"(
    if (add(40, 2) != 42) { return 1; }

    Point p = {3, 4};
    Point m = mirror(p);
    if (m.x != 4 || m.y != 3) { return 2; }
    Big big = widen(p);
    if (big.a != 3 || big.b != 4 || big.c != 7) { return 3; }
    swap(&p);
    if (p.x != 4 || p.y != 3) { return 4; }

    if (kind_of(-1) != Kind_low || kind_of(1) != Kind_high || Kind_low != -2) { return 5; }
    if (first_or(&p, 9) != 4 || first_or(NULL, 9) != 9) { return 6; }
    if (pick(&p, true) != &p || pick(&p, false) != NULL) { return 7; }

    Point points[3] = {{1, 0}, {2, 0}, {3, 0}};
    int seen = 0;
    if (each(points, 3, visit_point, &seen) != 6 || seen != 3) { return 8; }

    uint8_t bytes[4] = {1, 2, 3, 4};
    Slice_const_uint8_t view = {bytes, 4};
    if (sum(view) != 10) { return 9; }
    Slice_uint8_t whole = {bytes, 4};
    Slice_uint8_t rest = tail(whole);
    if (rest.ptr != bytes + 1 || rest.len != 3) { return 10; }

    Array_int32_t_4 values = {{1, 2, 3, 4}};
    if (total(values) != 10) { return 11; }
    Array_int32_t_4 made = filled(5);
    if (made.items[0] != 5 || made.items[3] != 8) { return 12; }

    if (lib_counter != 5) { return 13; }
    lib_counter = 6;
    if (primes[0] != 2 || primes[2] != 5) { return 14; }
)",
                        R"(
static int visit_point(const Point *p, void *user) {
    ++*(int *)user;
    return p->x;
}
)") == 0);
}

TEST_CASE("C passes the header's vectors the way ghoti takes them") {
    CHECK(run_c_against(R"(
const V4 = @Vector(4, f32);
const I2 = @Vector(2, i64);

export const vadd = fn(a: V4, b: V4): V4 { return a + b; };
export const widest = fn(v: I2): i64 { return if (v[0] > v[1]) v[0] else v[1]; };
)",
                        R"(
    Vector_4_float a = {1.0f, 2.0f, 3.0f, 4.0f};
    Vector_4_float b = {10.0f, 20.0f, 30.0f, 40.0f};
    Vector_4_float c = vadd(a, b);
    if (c[0] != 11.0f || c[1] != 22.0f || c[2] != 33.0f || c[3] != 44.0f) { return 1; }
    Vector_2_int64_t v = {5, 9};
    if (widest(v) != 9) { return 2; }
)") == 0);
}

TEST_CASE("C reads the header's attributes: noreturn, alignment and calling conventions") {
    CHECK(run_c_against(R"(
const Aligned = extern struct { a: u8, @[align(16)] b: u32 };

export const stop = fn(): noreturn { while (true) {} };
export const peek = fn(a: ^Aligned): u32 { return a.b; };
export const scaled = fn(a: i32, b: i32) callconv(.sysv): i32 { return a * b; };
export const apply = fn(f: extern fn(a: i32) callconv(.sysv): i32, a: i32): i32 {
    return f(a);
};
)",
                        R"(
    Aligned aligned = {1, 77};
    if (peek(&aligned) != 77) { return 1; }
    if (scaled(6, 7) != 42) { return 2; }
    if (apply(negate, 5) != -5) { return 3; }
    if (0) { stop(); }
)",
                        R"(
static int32_t API_SYSV_ABI negate(int32_t a) { return -a; }
)") == 0);
}

} // namespace ghoti::tests
