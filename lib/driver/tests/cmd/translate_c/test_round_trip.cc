#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/translate_c.hh"
#include "ghoti/config.h"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "translate_c/reader.hh"

namespace ghoti::tests {

namespace {

// A library whose exports use each kind of type a C header can declare
constexpr std::string_view LIBRARY{R"(
/// A point on the grid.
const Point = extern struct {
    /// Across.
    x: i32,
    y: i32,
};

const Kind = enum : u8 { plain, balanced = 4 };

const Event = extern struct {
    kind: c_int,
    @[flatten] body: extern union { key: u32, wheel: i16 },
};

/// A session only the library sees inside of.
const Session = opaque {};

export let mut counter: c_int = 3;
let mut slot: i32 = 0;

export const add = fn(a: i32, b: i32): i32 {
    return a + b;
};

/// The distance walked along the grid between two points.
export const manhattan = fn(a: ^Point, b: ^Point): u32 {
    let dx = if (a.x > b.x) a.x - b.x else b.x - a.x;
    let dy = if (a.y > b.y) a.y - b.y else b.y - a.y;
    return @intCast(dx + dy);
};

export const kind_of = fn(n: i32): Kind {
    return if (n > 0) .balanced else .plain;
};

export const key_of = fn(e: ^Event): u32 {
    return e.key;
};

export const open = fn(): ^mut Session {
    return @ptrCast(^mut Session, ^mut slot);
};

export const store = fn(s: ^mut Session, v: i32): void {
    *@ptrCast(^mut i32, s) = v;
};

export const load = fn(s: ^Session): i32 {
    return *@ptrCast(^i32, s);
};

export const bump = fn(): void {
    counter += 1;
};
)"};

// A program that reaches the library only through what its header translated back to
constexpr std::string_view CLIENT{R"(
import "api.gh" as api;

pub const main = fn(): i32 {
    let a: api.Point = .{ .x = 1, .y = 2 };
    let b: api.Point = .{ .x = 4, .y = 6 };
    if (api.add(40, 2) != 42) { return 1; }
    if (api.manhattan(^a, ^b) != 7) { return 2; }
    if (api.kind_of(5) != api.Kind_balanced) { return 3; }
    if (api.kind_of(-5) != api.Kind_plain) { return 4; }

    let e: api.Event = .{ .kind = 1, .anon0 = .{ .key = 77 } };
    if (api.key_of(^e) != 77 or e.key != 77) { return 5; }

    let s = api.open();
    api.store(s, 9);
    if (api.load(s) != 9) { return 6; }

    api.bump();
    if (api.counter != 4) { return 7; }
    return 0;
};
)"};

} // namespace

TEST_CASE("A library's emitted header translates back to declarations a program links against") {
    codegen::llvm_scope scope;
    tempdir             dir{"translate_c_round_trip"};
    dir.write("lib.gh", LIBRARY);
    dir.write("main.gh", CLIENT);

    // ghoti to C: the library's object and the header of its exports
    const auto     object{dir.path / "lib.o"};
    cmd::build_obj library{{.input_path  = dir.path / "lib.gh",
                            .output_path = object,
                            .emit_h_path = dir.path / "api.h"}};
    REQUIRE(library.execute());

    // C back to ghoti: the header, read with no C library but the compiler's own headers
    std::ostringstream   printed;
    cmd::translate_c_cmd translate{{.header             = dir.path / "api.h",
                                    .output             = dir.path / "api.gh",
                                    .no_system_includes = true,
                                    .strict             = true},
                                   printed};
    INFO(printed.str());
    REQUIRE(translate.execute());

    // The client names only `api.gh`, and its layout assertions hold for what the library built
    const auto     exe{dir.path /
                       (std::string{"main"} + std::string{codegen::get_default_output_extension(
                                                  codegen::output_type::EXECUTABLE)})};
    cmd::build_exe client{
        {.input_path = dir.path / "main.gh", .output_path = exe, .extra_objects = {object}}};
    REQUIRE(client.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 0);
}

// Opt-in: reads the C library on this machine, or the one `GHOTI_TEST_C_INCLUDE` names
TEST_CASE("Real C library headers read into modules the compiler accepts", "[.translate-c-real]") {
    const std::string header{GENERATE("stdio.h",
                                      "stdlib.h",
                                      "string.h",
                                      "math.h",
                                      "time.h",
                                      "errno.h",
                                      "limits.h",
                                      "signal.h",
                                      "setjmp.h")};
    CAPTURE(header);
    codegen::llvm_scope scope;
    tempdir             dir{"translate_c_real"};
    dir.write("api.h", "#include <" + header + ">\n");

    cmd::translate::options opts{.header = dir.path / "api.h", .output = dir.path / "api.gh"};
    if (const auto named{get_env("GHOTI_TEST_C_INCLUDE")}) {
        opts.system_include_dirs.emplace_back(*named);
    }
    // A machine with no C library has nothing here to read, which is not the translator failing
    translate_c::read_options search{};
    search.system_include_dirs = opts.system_include_dirs;
    if (!translate_c::find_header(header, dir.path, search)) {
        SKIP("no C library headers on this machine; name a folder of them in GHOTI_TEST_C_INCLUDE");
    }
    std::ostringstream   printed;
    cmd::translate_c_cmd translate{std::move(opts), printed};
    INFO(printed.str());
    REQUIRE(translate.execute());

    cmd::analyze_cmd analyze{{.input_path = dir.path / "api.gh"}, false};
    CHECK(analyze.execute());
}

} // namespace ghoti::tests
