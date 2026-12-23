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
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/options.hh"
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

    // Only an `extern("user")` declaration names the library, which the build reads before it
    // decides what `@cfg` says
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

TEST_CASE("Asking for a C library where the target has none fails the build") {
    const codegen::llvm_scope scope;
    const auto built{build_for(EXPECTS_NONE, "wasm32-unknown-unknown", codegen::c_runtime::LIBC)};
    CHECK_FALSE(built.built);
    CHECK(built.said.contains("links no C library"));
}

} // namespace ghoti::tests
