#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "codegen/llvm_scope.hh"
#include "codegen/mingw_runtime.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/options.hh"
#include "support/subprocess.hh" // IWYU pragma: keep
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

// Compiles only where the build told it the truth about the C library
constexpr std::string_view EXPECTS_LIBC{R"(
@cfg (!link_libc) { @compileError("built without a C library"); }
export const answer = fn(): i32 { return @cfgValue(link_libc == true => 42, _ => 0); };
)"};
constexpr std::string_view EXPECTS_NONE{R"(
@cfg (link_libc) { @compileError("built with a C library"); }
export const answer = fn(): i32 { return 42; };
)"};

struct outcome {
    bool        built;
    std::string said;
};

[[nodiscard]] auto build_for(std::string_view         source,
                             std::string_view         triple,
                             codegen::c_runtime       runtime,
                             std::vector<std::string> libraries = {}) -> outcome {
    const tempdir dir{"link_libc"};
    dir.write("main.gh", source);
    std::ostringstream said;
    cmd::build_obj     build{{.input_path  = dir.path / "main.gh",
                              .output_path = dir.path / "main.o",
                              .target_opts = {.triple_str = std::string{triple}},
                              .libraries   = std::move(libraries),
                              .c_runtime   = runtime},
                             said};
    const bool         built{build.execute().has_value()};
    return {.built = built, .said = said.str()};
}

} // namespace

TEST_CASE("`@cfg (link_libc)` reports whether the build's link brings a C library") {
    const codegen::llvm_scope scope;
    using enum codegen::c_runtime;
    const auto [triple, runtime, linked]{
        GENERATE(table<std::string_view, codegen::c_runtime, bool>({
            {"x86_64-unknown-linux-gnu", DETECT, false},
            {"x86_64-unknown-linux-gnu", NONE, false},
            {"x86_64-unknown-linux-gnu", LIBC, true},
            {"aarch64-apple-macosx", DETECT, true},
            {"x86_64-pc-windows-msvc", DETECT, false},
            {"x86_64-pc-windows-msvc", LIBC, true},
            {"wasm32-unknown-unknown", DETECT, false},
        }))};
    CAPTURE(triple, codegen::c_runtime_name(runtime));
    const auto matching{build_for(linked ? EXPECTS_LIBC : EXPECTS_NONE, triple, runtime)};
    INFO(matching.said);
    CHECK(matching.built);
    CHECK_FALSE(build_for(linked ? EXPECTS_NONE : EXPECTS_LIBC, triple, runtime).built);
}

TEST_CASE("A library the build names as the C library turns `link_libc` on") {
    const codegen::llvm_scope  scope;
    constexpr std::string_view linux_gnu{"x86_64-unknown-linux-gnu"};
    const auto with_c{build_for(EXPECTS_LIBC, linux_gnu, codegen::c_runtime::DETECT, {"c"})};
    INFO(with_c.said);
    CHECK(with_c.built);

    SECTION("unless the build is told to go without, which it warns about") {
        const auto without{build_for(EXPECTS_NONE, linux_gnu, codegen::c_runtime::NONE, {"c"})};
        CHECK(without.built);
        CHECK(without.said.contains("--c-runtime none leaves the C library out"));
        CHECK(without.said.contains("`-lc`"));
    }
}

TEST_CASE("A library only the source names turns `link_libc` on when it loads the C library") {
    const codegen::llvm_scope    scope;
    constexpr std::string_view   linux_gnu{"x86_64-unknown-linux-gnu"};
    const tempdir                dir{"link_libc_source"};
    const target::target_options target_opts{.triple_str = std::string{linux_gnu}};
    dir.write("probe.gh", "export(\"ghoti_probe\") const probe = fn(): i32 { return 7; };\n");
    // A stand-in C library, and a library that loads it
    cmd::build_lib libc{{.input_path  = dir.path / "probe.gh",
                         .output_path = dir.path / "libc.so",
                         .target_opts = target_opts,
                         .dynamic     = true}};
    REQUIRE(libc.execute());
    cmd::build_lib user{{.input_path    = dir.path / "probe.gh",
                         .output_path   = dir.path / "libuser.so",
                         .target_opts   = target_opts,
                         .library_paths = {dir.path},
                         .libraries     = {"c"},
                         .dynamic       = true}};
    REQUIRE(user.execute());

    // Only `extern("user")` names the library, which the build reads before it settles `@cfg`
    const auto named{GENERATE(as<std::string_view>{}, "user", "nothing_by_this_name")};
    CAPTURE(named);
    dir.write("main.gh",
              fmt::format("extern(\"{}\", \"ghoti_probe\") const probe: fn(): i32;\n"
                          "@cfg (link_libc) {{ pub const with_libc = true; }}\n"
                          "export const answer = fn(): i32 {{ _ = with_libc; return probe(); }};\n",
                          named));
    std::ostringstream said;
    cmd::build_obj     build{{.input_path    = dir.path / "main.gh",
                              .output_path   = dir.path / "main.o",
                              .target_opts   = {.triple_str = std::string{linux_gnu}},
                              .library_paths = {dir.path}},
                             said};
    INFO(said.str());
    CHECK(build.execute().has_value() == (named == "user"));
}

TEST_CASE(
    "A shared object with thread-locals turns `link_libc` on, as only its loader sets them up") {
    const codegen::llvm_scope    scope;
    const tempdir                dir{"link_libc_tls"};
    const target::target_options target_opts{.triple_str = "x86_64-unknown-linux-gnu"};
    dir.write("counter.gh",
              "threadlocal let mut count: u64 = 0;\n"
              "export const bump = fn(): u64 { count += 1; return count; };\n");
    dir.write("plain.gh", "export const one = fn(): u64 { return 1; };\n");
    for (const std::string_view name : {"counter", "plain"}) {
        cmd::build_lib library{{.input_path  = dir.path / fmt::format("{}.gh", name),
                                .output_path = dir.path / fmt::format("lib{}.so", name),
                                .target_opts = target_opts,
                                .dynamic     = true}};
        REQUIRE(library.execute());
    }

    std::ostringstream said;
    const auto         builds{[&](std::string_view   source,
                                  std::string        library,
                                  codegen::c_runtime runtime = codegen::c_runtime::DETECT) {
        dir.write("main.gh", source);
        cmd::build_obj build{{.input_path    = dir.path / "main.gh",
                              .output_path   = dir.path / "main.o",
                              .target_opts   = target_opts,
                              .library_paths = {dir.path},
                              .libraries     = {std::move(library)},
                              .c_runtime     = runtime},
                             said};
        return build.execute().has_value();
    }};
    CHECK(builds(EXPECTS_LIBC, "counter"));
    CHECK_FALSE(builds(EXPECTS_NONE, "counter"));
    // One with none of its own leaves the program free of the C library
    CHECK(builds(EXPECTS_NONE, "plain"));

    // Nothing else gives those thread-locals their storage, so leaving the library out is refused
    CHECK_FALSE(builds(EXPECTS_NONE, "counter", codegen::c_runtime::NONE));
    CHECK(said.str().contains("libcounter.so has thread-locals"));
    CHECK(said.str().contains("pass `--c-runtime libc`"));
    CHECK(builds(EXPECTS_NONE, "plain", codegen::c_runtime::NONE));
}

TEST_CASE("A program's code units share a variable named like a C function with no C library") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"link_libc_units"};
    // The variable lives in the first unit, and the others read it as a symbol left undefined
    dir.write("main.gh", R"(
let mut signal: i32 = 40;
@[inline(.never)] const first = fn(): i32 { signal += 1; return signal; };
@[inline(.never)] const second = fn(): i32 { signal += 1; return signal; };
@[inline(.never)] const third = fn(): i32 { return signal; };
pub const main = fn(): i32 { return first() + second() + third() - 125; };
)");
    const auto         units{GENERATE(u32{1}, u32{2}, u32{4})};
    std::ostringstream said;
    cmd::build_exe     build{{.input_path  = dir.path / "main.gh",
                              .output_path = dir.path / "main",
                              .target_opts = {.triple_str = "x86_64-unknown-linux-gnu"},
                              .opt_opts    = {.codegen_units = units}},
                             said};
    CAPTURE(units);
    INFO(said.str());
    CHECK(build.execute().has_value());
}

TEST_CASE("Asking for a C library where the target has none fails the build") {
    const codegen::llvm_scope scope;
    const auto built{build_for(EXPECTS_NONE, "wasm32-unknown-unknown", codegen::c_runtime::LIBC)};
    CHECK_FALSE(built.built);
    CHECK(built.said.contains("links no C library"));
}

TEST_CASE("A folder named for the C library has to hold one") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"link_libc_dir"};
    dir.write("main.gh", "pub const main = fn(): i32 { return 0; };\n");
    std::ostringstream said;
    cmd::build_exe     build{{.input_path  = dir.path / "main.gh",
                              .output_path = dir.path / "main",
                              .target_opts = {.triple_str = "x86_64-unknown-linux-gnu"},
                              .c_runtime   = codegen::c_runtime::LIBC,
                              .libc_dir    = dir.path},
                             said};
    CHECK_FALSE(build.execute());
    CHECK(said.str().contains("is not a C library folder"));
}

// Only a Linux machine has a C library to start a Linux program through and run it
#ifdef __linux__
TEST_CASE("A Linux program that links the C library starts through it and runs beside it") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"link_libc_run"};
    // Declared by hand, since the machine may have no C library headers to include
    dir.write("hooks.c", R"(
int close(int fd);
int* __errno_location(void);

static int constructed;
__attribute__((constructor)) static void construct(void) { constructed = 7; }
int was_constructed(void) { return constructed; }

int failed_close(void) {
    close(-1);
    return *__errno_location();
}
)");
    // Before the C library started the program, its thread pointer was replaced and this crashed
    dir.write("main.gh", R"(
import std;

threadlocal let mut counter: u64 = 41;

extern const was_constructed: extern fn(): c_int;
extern const failed_close: extern fn(): c_int;

pub const main = fn(args: [][:0]u8): u8 {
    counter += 1;
    if (!@cfgValue(link_libc)) return 1;
    if (was_constructed() != 7) return 2;
    if (failed_close() != 9) return 3;
    if (counter != 42) return 4;
    if (args.len != 2) return 5;
    return match (std.process.env_var(std.heap.page_allocator, "GHOTI_LINK_LIBC_PROBE")) {
        .ok(|_|) => 0,
        .err(|_|) => 6,
    };
};
)");
    // Either the flag brings the library, or the C object's own calls do
    const auto     runtime{GENERATE(codegen::c_runtime::LIBC, codegen::c_runtime::DETECT)};
    const auto     exe{dir.path / "main"};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .extra_objects = {dir.path / "hooks.c"},
                          .c_runtime     = runtime,
                          .c_headers     = {.no_system_includes = true}}};
    REQUIRE(build.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{"env", "GHOTI_LINK_LIBC_PROBE=1", exe.string(), "one"})) ==
          0);
}

TEST_CASE("A thread of a Linux program that links the C library has the library's own state") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"link_libc_thread"};
    dir.write("hooks.c", R"(
int close(int fd);
int* __errno_location(void);

int failed_close(void) {
    close(-1);
    return *__errno_location();
}
void* errno_address(void) { return __errno_location(); }
)");
    // A thread the C library didn't make would share the main thread's `errno`, or have none
    dir.write("main.gh", R"(
import std;

extern const failed_close: extern fn(): c_int;
extern const errno_address: extern fn(): ^mut opaque;

const Seen = struct { failed: c_int, at: usize };

pub const main = fn(): u8 {
    if (!@cfgValue(link_libc)) return 1;
    let mine = @intFromPtr(errno_address());
    let .ok(|thread|) = std.thread.spawn(std.heap.page_allocator, fn(): Seen {
        return .{ .failed = failed_close(), .at = @intFromPtr(errno_address()) };
    }) else return 2;
    let seen = (move thread).join();
    if (seen.failed != 9) return 3;
    if (seen.at == mine) return 4;
    return 0;
};
)");
    const auto     exe{dir.path / "main"};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .extra_objects = {dir.path / "hooks.c"},
                          .c_headers     = {.no_system_includes = true}}};
    REQUIRE(build.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 0);
}
#endif

} // namespace ghoti::tests
