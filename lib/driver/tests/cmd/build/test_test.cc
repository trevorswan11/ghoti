#include <filesystem>
#include <fstream>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/ostream.h>

#include "codegen/llvm_scope.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/test.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("test command execution") {
    SECTION("Non-existent input file returns FILE_NOT_FOUND") {
        const codegen::llvm_scope scope;
        cmd::test_cmd             cmd{{
            .input_path = "non_existent_file_12345.gh",
        }};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::FILE_NOT_FOUND);
    }

    SECTION("Valid source file with passing test compiles and runs cleanly") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_pass.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "simple passing test" {{
                    let a = 10 + 20;
                    @expect(a == 30);
                    @require(a > 0);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("A user-defined `main` does not hijack the test runner entry point") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_user_main.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const main = fn(): i32 {{
                    return 3;
                }};

                test "passes" {{
                    @expect(main() == 3);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("--filter builds only the tests whose name contains one of its texts") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_filter.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "adds numbers" {{ @expect(1 + 1 == 2); }}
                test "fails on purpose" {{ @expect(false); }}
            )");
        }

        cmd::test_cmd kept{{.input_path = src_file, .test_filters = {"adds"}}};
        CHECK(kept.execute());
        cmd::test_cmd both{{.input_path = src_file, .test_filters = {"adds", "purpose"}}};
        CHECK_FALSE(both.execute());
    }

    SECTION("Source file with no test blocks compiles, runs, and exits cleanly") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_no_tests.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                pub const add = fn(a: i32, b: i32): i32 {{
                    return a + b;
                }};
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("Test file with failing assertion returns non-zero exit code") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_fail.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "failing require test" {{
                    @require(1 == 2);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        CHECK(!cmd.execute());
    }

    SECTION("A plain (non-test-wrapped) import does not discover the imported module's tests") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_plain.gh"};
        const tempfile            main_file{"test_driver_main_plain.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                pub const helper_val = 42;

                test "imported module test" {{
                    @require(false);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                import "{}" as helper;

                test "main module test" {{
                    @expect(helper.helper_val == 42);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("Tests in a `test { import ... }`-nested module are discovered and executed") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper.gh"};
        const tempfile            main_file{"test_driver_main.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                pub const helper_val = 42;

                test "imported module test" {{
                    @expect(helper_val == 42);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                test {{
                    import "{}" as helper;
                }}

                test "main module test" {{
                    @expect(true);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("Failing test in a `test { import ... }`-nested module fails test run") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_fail.gh"};
        const tempfile            main_file{"test_driver_main_pass.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                pub const helper_val = 42;

                test "imported module failing test" {{
                    @require(false);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                test {{
                    import "{}" as helper;
                }}

                test "main module test" {{
                    @expect(true);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        CHECK(!cmd.execute());
    }

    SECTION("An unaliased `test { import \"x.gh\"; }` import (no `as` at all) is discovered") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_noalias.gh"};
        const tempfile            main_file{"test_driver_main_noalias.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                test "imported module failing test" {{
                    @require(false);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                test {{
                    import "{}";
                }}

                test "main module test" {{
                    @expect(true);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        CHECK(!cmd.execute());
    }

    SECTION("An import inside a block or a function of a test is discovered") {
        const codegen::llvm_scope scope;
        const auto*    written{GENERATE("{{ import \"{}\"; }}",
                                        "if (true) {{ import \"{}\"; }}",
                                        "const f = fn(): void {{ import \"{}\" as _; }}; f();")};
        const tempfile helper_file{"test_driver_helper_nested.gh"};
        const tempfile main_file{"test_driver_main_nested.gh"};
        const auto     name{helper_file.path.filename().string()};
        std::ofstream{helper_file.path} << "test \"failing\" { @require(false); }";
        std::ofstream{main_file.path} << "test { " << fmt::format(fmt::runtime(written), name)
                                      << " }";

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        // What the runner exits with for a failing test, where not compiling has a code of its own
        CHECK(UNWRAP_ERR(cmd.execute()) == static_cast<clap::error>(1));
    }

    SECTION("An import right after a test's `}` isn't one of the test's") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_adjacent.gh"};
        const tempfile            main_file{"test_driver_main_adjacent.gh"};
        std::ofstream{helper_file.path} << "test \"failing\" { @require(false); }";
        std::ofstream{main_file.path}
            << fmt::format("test {{}}import \"{}\" as _;", helper_file.path.filename().string());

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        CHECK(cmd.execute());
    }

    SECTION("A plain top-level import with a discardable (`as _`) alias is not discovered") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_discard.gh"};
        const tempfile            main_file{"test_driver_main_discard_plain.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                test "imported module failing test" {{
                    @require(false);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                import "{}" as _;

                test "main module test" {{
                    @expect(true);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("A `test { import \"x.gh\" as _; }` discardable-alias import is still discovered") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_discard2.gh"};
        const tempfile            main_file{"test_driver_main_discard_test.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                test "imported module failing test" {{
                    @require(false);
                }}
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                test {{
                    import "{}" as _;
                }}

                test "main module test" {{
                    @expect(true);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{
            .input_path = main_file,
        }};
        CHECK(!cmd.execute());
    }

    SECTION("A discardable-alias import binds no accessible symbol") {
        const codegen::llvm_scope scope;
        const tempfile            helper_file{"test_driver_helper_discard3.gh"};
        const tempfile            main_file{"test_driver_main_discard_inaccessible.gh"};

        {
            std::ofstream out{helper_file.path};
            fmt::print(out, R"(
                pub const helper_val = 42;
            )");
        }

        {
            std::ofstream out{main_file.path};
            fmt::print(out,
                       R"(
                import "{}" as _;

                test "tries to use the discarded alias" {{
                    @expect(helper.helper_val == 42);
                }}
            )",
                       helper_file.path.filename().string());
        }

        cmd::test_cmd cmd{{.input_path = main_file}};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("A non-weak `test_runner` overrides the builtin default and passes") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_custom_runner_pass.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "sample test" {{
                    @require(false);
                }}

                pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {{
                    _ = args;
                    _ = tests;
                    return 0;
                }};
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("An overriding `test_runner` returning non-zero fails test_cmd execution") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_custom_runner_fail.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "sample test" {{
                    @expect(true);
                }}

                pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {{
                    _ = args;
                    _ = tests;
                    return 12;
                }};
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        CHECK(!cmd.execute());
    }

    SECTION("A `test_runner` missing the args parameter is rejected") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_bad_runner_arity.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "noop" {{ @expect(true); }}

                pub const test_runner = fn(tests: []builtin.Test): i32 {{
                    _ = tests;
                    return 0;
                }};
            )");
        }

        cmd::test_cmd cmd{{.input_path = src_file}};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("A `test_runner` with the wrong return type is rejected") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_bad_runner_ret.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "noop" {{ @expect(true); }}

                pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): void {{
                    _ = args;
                    _ = tests;
                }};
            )");
        }

        cmd::test_cmd cmd{{.input_path = src_file}};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::COMPILATION_FAILED);
    }

    SECTION("`forwarded_args` reach the test binary's argv") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_forward_args.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                test "noop" {{ @expect(true); }}

                pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {{
                    _ = tests;
                    if (args.len == 3) {{ return 0; }} // args passed through from runtime
                    if (args.len == 0) {{ return 0; }} // empty fallback on windows due to sysroot
                    return 4;
                }};
            )");
        }

        cmd::test_cmd cmd{{
            .input_path     = src_file,
            .forwarded_args = {"alpha", "beta"},
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("-o writes the test binary to the given path and keeps it") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_keep_binary.gh"};
        tempfile                  out_path{"kept_test_binary"};
        out_path.path.replace_extension(
            codegen::get_default_output_extension(codegen::output_type::EXECUTABLE));

        {
            std::ofstream out{src_file.path};
            fmt::print(out, "test \"noop\" {{ @expect(true); }}");
        }

        cmd::test_cmd cmd{{
            .input_path      = src_file,
            .output_path     = out_path,
            .output_explicit = true,
        }};
        REQUIRE(cmd.execute());
        CHECK(path_utils::exists(out_path));
    }

    // `std.meta` folds the dependent return type, whose nodes live in this file and not in meta's
    SECTION("A dependent return type read through std.meta folds in its own module") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_foreign_deferred.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                import std;

                const widen = fn(comptime T: type, v: T): @Int(.unsigned, @typeInfo(T).int.bits + 1) {{
                    const R = std.meta.return_type(@TypeOf(widen));
                    return @as(R, v);
                }};

                test "widen" {{
                    @expect(widen(u32, 1) == 1u33);
                    @expect(widen(u4, 9) == 9u5);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    // The caller's own `T` must not leak into the callee's dependent return type
    SECTION("A self-referential dependent return type folds under a caller binding the same name") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_self_deferred_shadow.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                import std;
                const math = std.math;

                const Significand = fn(comptime T: type): type {{
                    const bits = math.ceil_power_of_two(@as(u16, math.float_fractional_bits(T) + 1))!;
                    return @Int(.unsigned, bits);
                }};

                test "significand" {{
                    @expect(Significand(f32) == u32);
                    @expect(Significand(f64) == u64);
                    @expect(Significand(f16) == u16);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }

    SECTION("A type built up in a `comptime let mut` initializes after other generic tests") {
        const codegen::llvm_scope scope;
        const tempfile            src_file{"test_driver_comptime_type_var.gh"};

        {
            std::ofstream out{src_file.path};
            fmt::print(out, R"(
                import std;

                const Counter = struct {{
                    n: u32,
                    limit: u32,
                    pub const next = fn(&mut self): std.Option(u32) {{
                        if (self.n >= self.limit) {{ return .none; }}
                        self.n += 1;
                        return .some(self.n);
                    }};
                }};

                const first_even = fn(xs: []u32): std.Option(u32) {{
                    for (xs) |x| {{ if (x % 2 == 0) {{ return .some(x); }} }}
                    return .none;
                }};

                const half_of_first_even = fn(xs: []u32): std.Option(u32) {{
                    let v = first_even(xs)?;
                    return .some(v / 2);
                }};

                const Wrap = fn(comptime T: type): type {{ return struct {{ inner: T }}; }};

                const fail_after = fn(log: &mut u32): std.Result(void, bool) {{
                    errdefer log += 10;
                    defer log += 1;
                    return .err(true);
                }};

                test "while capture iterator" {{
                    let mut c = Counter{{ .n = 0, .limit = 3 }};
                    let mut total: u32 = 0;
                    while (c.next()) |v| {{ total += v; }}
                    @expect(total == 6);
                }}

                test "option" {{
                    let xs = [_]u32{{ 3, 8, 5 }};
                    @expect(half_of_first_even(xs[0..]) == .some(@as(u32, 4)));
                    let ys = [_]u32{{ 1, 3 }};
                    @expect(half_of_first_even(ys[0..]) == .none);
                }}

                test "comptime let mut type building" {{
                    comptime let mut T: type = u8;
                    unroll for (0..3) |_| {{ T = Wrap(T); }}
                    let w: T = .{{ .inner = .{{ .inner = .{{ .inner = 5 }} }} }};
                    @expect(w.inner.inner.inner == 5);
                }}
            )");
        }

        cmd::test_cmd cmd{{
            .input_path = src_file,
        }};
        REQUIRE(cmd.execute());
    }
}

} // namespace ghoti::tests
