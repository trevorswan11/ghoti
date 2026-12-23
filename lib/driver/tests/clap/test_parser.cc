#include <algorithm>
#include <array>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/build/run.hh"
#include "driver/cmd/build/test.hh"
#include "driver/cmd/format/formatter.hh"
#include "driver/cmd/repl/shell.hh"
#include "sema/context.hh"
#include "support/subprocess.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("Error with no args") {
    const mock_argv    args{"ghoti"};
    std::ostringstream error_ss;
    clap::parser       parser{args.argc(), args.argv(), error_ss, false};
    CHECK(UNWRAP_ERR(parser.parse()) == clap::error::MISSING_SUBCOMMAND);
    CHECK_FALSE(error_ss.view().empty());
}

TEST_CASE("REPL subcommand parser") {
    const mock_argv args{"ghoti", "repl"};
    clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
    auto            cmd{UNWRAP(parser.parse())};
    CHECK(cmd->is<cmd::shell>());
}

TEST_CASE("build-obj subcommand parser") {
    SECTION("Basic positional input file with default output path") {
        const mock_argv args{"ghoti", "build-obj", "src/main.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "src/main.gh");
        const auto expected_default{
            fmt::format("ghoti-out/main{}",
                        codegen::get_default_output_extension(codegen::output_type::OBJECT))};
        CHECK(opts.output_path == expected_default);
        CHECK(opts.opt_opts.level == target::opt_level::O0);
    }

    SECTION("Explicit output path") {
        const mock_argv args{"ghoti", "build-obj", "-o", "bin/out.o", "main.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "main.gh");
        CHECK(opts.output_path == "bin/out.o");
    }

    SECTION("Runtime safety follows the build mode") {
        const auto safety_for{[](std::string_view mode) {
            const mock_argv args{"ghoti", "build-obj", "--mode", std::string{mode}, "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            return build_cmd.get_opts().runtime_safety;
        }};
        CHECK(safety_for("debug"));
        CHECK(safety_for("release_safe"));
        CHECK_FALSE(safety_for("release_fast"));
        CHECK_FALSE(safety_for("release_small"));
    }

    SECTION("Target options parsing") {
        const mock_argv args{"ghoti",
                             "build-obj",
                             "--target",
                             "x86_64-unknown-linux-gnu",
                             "--cpu",
                             "skylake",
                             "--features",
                             "+avx2",
                             "main.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
        const auto&     target_opts{build_cmd.get_opts().target_opts};
        CHECK(UNWRAP(target_opts.triple_str) == "x86_64-unknown-linux-gnu");
        CHECK(target_opts.cpu == "skylake");
        CHECK(target_opts.features == "+avx2");
    }

    SECTION("Build mode parsing") {
        SECTION("Default is debug at O0") {
            const mock_argv args{"ghoti", "build-obj", "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            const auto&     opts{build_cmd.get_opts()};
            CHECK(opts.mode == sema::optimize_mode::DEBUG);
            CHECK(opts.opt_opts.level == target::opt_level::O0);
        }

        SECTION("Each release mode picks its optimization level") {
            const auto level_for{[](std::string_view flag, std::string_view mode) {
                const mock_argv args{
                    "ghoti", "build-obj", std::string{flag}, std::string{mode}, "main.gh"};
                clap::parser parser{args.argc(), args.argv(), std::cerr, false};
                auto         cmd{UNWRAP(parser.parse())};
                const auto&  build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
                return build_cmd.get_opts().opt_opts.level;
            }};
            CHECK(level_for("--mode", "release_safe") == target::opt_level::O2);
            CHECK(level_for("--mode", "release_fast") == target::opt_level::O3);
            CHECK(level_for("-M", "release_small") == target::opt_level::Oz);
        }

        SECTION("Pass debugging and timing flags") {
            const mock_argv args{
                "ghoti", "build-obj", "--debug-passes", "--time-passes", "main.gh"};
            clap::parser parser{args.argc(), args.argv(), std::cerr, false};
            auto         cmd{UNWRAP(parser.parse())};
            const auto&  build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            const auto&  opts{build_cmd.get_opts()};
            CHECK(opts.opt_opts.debug_logging);
            CHECK(opts.opt_opts.time_passes);
        }

        SECTION("An unknown or empty build mode is an error") {
            const auto         mode{GENERATE(as<std::string_view>{}, "fast", "")};
            const mock_argv    args{"ghoti", "build-obj", "--mode", mode, "main.gh"};
            std::ostringstream error_ss;
            clap::parser       parser{args.argc(), args.argv(), error_ss, false};
            CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_OPTIMIZATION);
            CHECK_FALSE(error_ss.view().empty());
        }
    }

    SECTION("--emit-* capture a file path after `=`, absent by default") {
        {
            const mock_argv args{"ghoti", "build-obj", "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            CHECK_FALSE(build_cmd.get_opts().emit_gir_path);
            CHECK_FALSE(build_cmd.get_opts().emit_llvm_ir_path);
            CHECK_FALSE(build_cmd.get_opts().emit_llvm_bc_path);
            CHECK_FALSE(build_cmd.get_opts().emit_asm_path);
        }
        {
            const mock_argv args{"ghoti",
                                 "build-obj",
                                 "--emit-gir=a.gir",
                                 "--emit-llvm-ir=b.ll",
                                 "--emit-llvm-bc=b.bc",
                                 "--emit-asm=c.s",
                                 "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            const auto&     opts{build_cmd.get_opts()};
            CHECK(UNWRAP(opts.emit_gir_path) == "a.gir");
            CHECK(UNWRAP(opts.emit_llvm_ir_path) == "b.ll");
            CHECK(UNWRAP(opts.emit_llvm_bc_path) == "b.bc");
            CHECK(UNWRAP(opts.emit_asm_path) == "c.s");
        }
    }

    SECTION("A bare --emit-* writes beside the program, named for it") {
        const auto parsed{[](std::vector<std::string> argv) {
            const mock_argv args{std::move(argv)};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            return UNWRAP(cmd->as_opt<cmd::build_obj>()).get_opts();
        }};

        // The input before it is still the input, not its file
        const auto beside{
            parsed({"ghoti", "build-obj", "--emit-llvm-ir", "--emit-llvm-bc", "src/main.gh"})};
        CHECK(beside.input_path == "src/main.gh");
        CHECK(UNWRAP(beside.emit_llvm_ir_path) == std::filesystem::path{"ghoti-out"} / "main.ll");
        CHECK(UNWRAP(beside.emit_llvm_bc_path) == std::filesystem::path{"ghoti-out"} / "main.bc");

        const auto moved{
            parsed({"ghoti", "build-obj", "--out-dir", "build", "main.gh", "--emit-asm"})};
        CHECK(moved.output_path.parent_path() == "build");
        CHECK(UNWRAP(moved.emit_asm_path) == std::filesystem::path{"build"} / "main.s");

        // A named output names its dumps too
        const auto named{
            parsed({"ghoti", "build-obj", "-o", "bin/prog.o", "main.gh", "--emit-gir"})};
        CHECK(UNWRAP(named.emit_gir_path) == std::filesystem::path{"bin"} / "prog.gir");
    }

    SECTION("--emit-gir takes its file only after `=`") {
        const mock_argv    args{"ghoti", "build-obj", "main.gh", "--emit-gir", "a.gir"};
        std::ostringstream error_ss;
        clap::parser       parser{args.argc(), args.argv(), error_ss, false};
        CHECK_FALSE(parser.parse());
    }

    SECTION("Module argument parsing (-m / --module)") {
        SECTION("Single module argument") {
            const mock_argv args{"ghoti", "build-obj", "-m", "math,src/math.gh", "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            const auto&     mods{build_cmd.get_opts().modules};
            REQUIRE(mods.size() == 1);
            CHECK(mods[0].name == "math");
            CHECK(mods[0].path == "src/math.gh");
        }

        SECTION("Multiple module arguments") {
            const mock_argv args{"ghoti",
                                 "build-obj",
                                 "-m",
                                 "math,src/math.gh",
                                 "--module",
                                 "io,src/io.gh",
                                 "main.gh"};
            clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
            auto            cmd{UNWRAP(parser.parse())};
            const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_obj>())};
            const auto&     mods{build_cmd.get_opts().modules};
            REQUIRE(mods.size() == 2);
            CHECK(mods[0].name == "math");
            CHECK(mods[0].path == "src/math.gh");
            CHECK(mods[1].name == "io");
            CHECK(mods[1].path == "src/io.gh");
        }

        SECTION("Invalid module specification returns error") {
            const mock_argv    args{"ghoti", "build-obj", "-m", "invalid_no_comma", "main.gh"};
            std::ostringstream error_ss;
            clap::parser       parser{args.argc(), args.argv(), error_ss, false};
            CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_MODULE_SPEC);
            CHECK_FALSE(error_ss.view().empty());
        }
    }
}

TEST_CASE("build-exe subcommand parser") {
    SECTION("Basic positional input file with options") {
        const mock_argv args{"ghoti", "build-exe", "-o", "bin/myprog", "src/main.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_exe>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "src/main.gh");
        CHECK(opts.output_path == "bin/myprog");
        CHECK(opts.opt_opts.level == target::opt_level::O0);
    }
}

TEST_CASE("--no-compiler-rt and --strip are accepted by every linking subcommand") {
    const auto compiler_rt_of{[](std::vector<std::string> argv) -> bool {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) { return exe->get_opts().compiler_rt; }
        if (const auto lib{cmd->as_opt<cmd::build_lib>()}) { return lib->get_opts().compiler_rt; }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) { return run->get_opts().compiler_rt; }
        return UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts().compiler_rt;
    }};

    for (const std::string sub : {"build-exe", "build-lib", "run", "test"}) {
        CHECK(compiler_rt_of({"ghoti", sub, "main.gh"}));
        CHECK_FALSE(compiler_rt_of({"ghoti", sub, "--no-compiler-rt", "main.gh"}));
    }

    const auto strips{[](std::vector<std::string> argv) -> bool {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) { return exe->get_opts().strip; }
        if (const auto lib{cmd->as_opt<cmd::build_lib>()}) { return lib->get_opts().strip; }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) { return run->get_opts().strip; }
        return UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts().strip;
    }};
    for (const std::string sub : {"build-exe", "build-lib", "run", "test"}) {
        CHECK_FALSE(strips({"ghoti", sub, "main.gh"}));
        CHECK(strips({"ghoti", sub, "--strip", "main.gh"}));
    }

    // An object file is never linked, so the flag means nothing there
    const mock_argv    args{"ghoti", "build-obj", "--no-compiler-rt", "main.gh"};
    std::ostringstream error_ss;
    clap::parser       parser{args.argc(), args.argv(), error_ss, false};
    CHECK_FALSE(parser.parse());
}

TEST_CASE("--stack-size takes bytes or a size with a unit, for whatever links an executable") {
    const auto stack_of{[](std::vector<std::string> argv) -> stdx::option<u64> {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) { return exe->get_opts().stack_size; }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) { return run->get_opts().stack_size; }
        return UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts().stack_size;
    }};
    for (const std::string sub : {"build-exe", "run", "test"}) {
        CAPTURE(sub);
        CHECK_FALSE(stack_of({"ghoti", sub, "main.gh"}));
        CHECK(stack_of({"ghoti", sub, "--stack-size", "65536", "main.gh"}) ==
              stdx::option<u64>{65'536});
        CHECK(stack_of({"ghoti", sub, "--stack-size", "32MiB", "main.gh"}) ==
              stdx::option<u64>{33'554'432});
    }

    // No stack is empty, and a library has none of its own
    for (const auto& argv :
         {std::vector<std::string>{"ghoti", "build-exe", "--stack-size", "0", "main.gh"},
          std::vector<std::string>{"ghoti", "build-lib", "--stack-size", "4096", "main.gh"}}) {
        const mock_argv    args{argv};
        std::ostringstream error_ss;
        clap::parser       parser{args.argc(), args.argv(), error_ss, false};
        CHECK_FALSE(parser.parse());
    }
}

TEST_CASE("Debug info follows the mode unless a flag says otherwise, and never survives --strip") {
    const auto debug_info_of{[](std::vector<std::string> argv) -> bool {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto      both{[](const cmd::build::options& opts) {
            CHECK(opts.debug_info == opts.opt_opts.debug_info);
            return opts.debug_info;
        }};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) { return both(exe->get_opts()); }
        if (const auto obj{cmd->as_opt<cmd::build_obj>()}) { return both(obj->get_opts()); }
        if (const auto lib{cmd->as_opt<cmd::build_lib>()}) { return both(lib->get_opts()); }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) { return both(run->get_opts()); }
        return both(UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts());
    }};

    for (const std::string sub : {"build-exe", "build-obj", "build-lib", "run", "test"}) {
        CAPTURE(sub);
        CHECK(debug_info_of({"ghoti", sub, "main.gh"}));
        CHECK_FALSE(debug_info_of({"ghoti", sub, "-M", "release_fast", "main.gh"}));
        CHECK(debug_info_of({"ghoti", sub, "--debug-info", "-M", "release_fast", "main.gh"}));
        CHECK_FALSE(debug_info_of({"ghoti", sub, "--no-debug-info", "main.gh"}));
    }

    // A stripped image has no place for it, and says so when it was asked for
    CHECK_FALSE(debug_info_of({"ghoti", "build-exe", "--strip", "main.gh"}));
    const mock_argv    asked{"ghoti", "build-exe", "--strip", "--debug-info", "main.gh"};
    std::ostringstream warned;
    clap::parser       stripping{asked.argc(), asked.argv(), warned, false};
    const auto         stripped{UNWRAP(stripping.parse())};
    CHECK_FALSE(UNWRAP(stripped->as_opt<cmd::build_exe>()).get_opts().debug_info);
    CHECK(warned.str().contains("--strip leaves out the debug info"));

    const mock_argv    both{"ghoti", "build-exe", "--debug-info", "--no-debug-info", "main.gh"};
    std::ostringstream error_ss;
    clap::parser       conflicting{both.argc(), both.argv(), error_ss, false};
    CHECK_FALSE(conflicting.parse());
}

TEST_CASE("--lto holds for an image that links in a release mode, and for nothing else") {
    const auto lto_of{[](std::vector<std::string> argv) -> bool {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) {
            return exe->get_opts().lto && exe->get_opts().opt_opts.lto;
        }
        if (const auto lib{cmd->as_opt<cmd::build_lib>()}) {
            return lib->get_opts().lto && lib->get_opts().opt_opts.lto;
        }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) {
            return run->get_opts().lto && run->get_opts().opt_opts.lto;
        }
        const auto& opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        return opts.lto && opts.opt_opts.lto;
    }};

    for (const std::string sub : {"build-exe", "run", "test"}) {
        CHECK(lto_of({"ghoti", sub, "--lto", "-M", "release_fast", "main.gh"}));
        CHECK_FALSE(lto_of({"ghoti", sub, "-M", "release_fast", "main.gh"}));
        // Unoptimized code has nothing for the linker to finish
        CHECK_FALSE(lto_of({"ghoti", sub, "--lto", "main.gh"}));
    }

    // A dynamic library links, where a static one holds native objects for any linker
    CHECK(lto_of({"ghoti", "build-lib", "--dynamic", "--lto", "-M", "release_fast", "main.gh"}));
    CHECK_FALSE(lto_of({"ghoti", "build-lib", "--lto", "-M", "release_fast", "main.gh"}));

    const mock_argv    args{"ghoti", "build-obj", "--lto", "main.gh"};
    std::ostringstream error_ss;
    clap::parser       parser{args.argc(), args.argv(), error_ss, false};
    CHECK_FALSE(parser.parse());
}

TEST_CASE("Every subcommand that analyzes takes the flags C headers are read with") {
    const auto options_of{[](const std::string& sub) -> cmd::build::options {
        const mock_argv args{{"ghoti",
                              sub,
                              "-I",
                              "inc",
                              "--isystem",
                              "sys",
                              "-D",
                              "WIDE=1",
                              "-U",
                              "NARROW",
                              "--std",
                              "c11",
                              "--no-system-includes",
                              "--cache-dir",
                              "out/cache",
                              "main.gh"}};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        if (const auto exe{cmd->as_opt<cmd::build_exe>()}) { return exe->get_opts(); }
        if (const auto lib{cmd->as_opt<cmd::build_lib>()}) { return lib->get_opts(); }
        if (const auto obj{cmd->as_opt<cmd::build_obj>()}) { return obj->get_opts(); }
        if (const auto run{cmd->as_opt<cmd::run_cmd>()}) { return run->get_opts(); }
        if (const auto test{cmd->as_opt<cmd::test_cmd>()}) { return test->get_opts(); }
        return UNWRAP(cmd->as_opt<cmd::analyze_cmd>()).get_opts();
    }};

    for (const std::string sub :
         {"build-exe", "build-lib", "build-obj", "run", "test", "analyze"}) {
        CAPTURE(sub);
        const auto opts{options_of(sub)};
        CHECK(opts.c_headers.include_dirs == std::vector<std::string>{"inc"});
        CHECK(opts.c_headers.system_include_dirs == std::vector<std::string>{"sys"});
        CHECK(opts.c_headers.defines == std::vector<std::string>{"WIDE=1"});
        CHECK(opts.c_headers.undefines == std::vector<std::string>{"NARROW"});
        CHECK(opts.c_headers.standard == "c11");
        CHECK(opts.c_headers.no_system_includes);
        CHECK(UNWRAP(opts.cache_dir) == "out/cache");
    }
}

TEST_CASE("build-lib subcommand parser") {
    SECTION("Basic positional input file with default output path") {
        const mock_argv args{"ghoti", "build-lib", "src/lib.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_lib>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "src/lib.gh");
        const auto expected_default{fmt::format(
            "ghoti-out/lib{}",
            codegen::get_default_output_extension(codegen::output_type::STATIC_LIBRARY))};
        CHECK(opts.output_path == expected_default);
        CHECK(opts.opt_opts.level == target::opt_level::O0);
        CHECK_FALSE(opts.dynamic);
    }

    SECTION("Explicit output path") {
        const mock_argv args{"ghoti", "build-lib", "-o", "lib/mylib.a", "lib.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_lib>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "lib.gh");
        CHECK(opts.output_path == "lib/mylib.a");
    }

    SECTION("Dynamic library flag parsing (--dynamic / --shared)") {
        const mock_argv args{"ghoti", "build-lib", "--dynamic", "src/lib.gh"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     build_cmd{UNWRAP(cmd->as_opt<cmd::build_lib>())};

        const auto& opts{build_cmd.get_opts()};
        CHECK(opts.input_path == "src/lib.gh");
        CHECK(opts.dynamic);
    }
}

TEST_CASE("test subcommand parser") {
    SECTION("ghoti test input.gh parses into test command") {
        const mock_argv args{"ghoti", "test", "my_test.gh"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        CHECK(p.parse());
    }

    SECTION("no forwarded args and not output-explicit by default") {
        const mock_argv args{"ghoti", "test", "my_test.gh"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        CHECK(opts.input_path == "my_test.gh");
        CHECK(opts.forwarded_args.empty());
        CHECK_FALSE(opts.output_explicit);
    }

    SECTION("--filter repeats, each taking one text, before the input or after it") {
        const mock_argv args{"ghoti", "test", "--filter", "a", "my_test.gh", "--filter", "b c"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        CHECK(opts.input_path == "my_test.gh");
        CHECK(opts.test_filters == std::vector<std::string>{"a", "b c"});
        CHECK(opts.forwarded_args.empty());
    }

    SECTION("args after -- are forwarded to the test binary") {
        const mock_argv args{"ghoti", "test", "my_test.gh", "--", "alpha", "--beta"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        CHECK(opts.input_path == "my_test.gh");
        REQUIRE(opts.forwarded_args.size() == 2);
        CHECK(opts.forwarded_args[0] == "alpha");
        CHECK(opts.forwarded_args[1] == "--beta");
    }

    SECTION("bare trailing args are forwarded too") {
        const mock_argv args{"ghoti", "test", "my_test.gh", "one", "two"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        CHECK(std::ranges::equal(opts.forwarded_args, std::array{"one", "two"}));
    }

    SECTION("-o marks the output explicit and keeps the path") {
        const mock_argv args{"ghoti", "test", "-o", "built_test.exe", "my_test.gh"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     opts{UNWRAP(cmd->as_opt<cmd::test_cmd>()).get_opts()};
        CHECK(opts.output_path == "built_test.exe");
        CHECK(opts.output_explicit);
    }
}

TEST_CASE("analyze subcommand parser") {
    SECTION("ghoti analyze input.gh writes nothing and isn't a test build by default") {
        const mock_argv args{"ghoti", "analyze", "src/main.gh"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     analyze{UNWRAP(cmd->as_opt<cmd::analyze_cmd>())};
        CHECK(analyze.get_opts().input_path == "src/main.gh");
        CHECK(analyze.get_opts().output_path.empty());
        CHECK_FALSE(analyze.get_opts().emit_gir_path);
        CHECK_FALSE(analyze.get_opts().emit_uir_path);
        CHECK_FALSE(analyze.is_test());
    }

    SECTION("--test, the dumps, and the analysis options are accepted") {
        const mock_argv args{"ghoti",
                             "analyze",
                             "--test",
                             "--emit-gir=a.gir",
                             "--emit-uir=a.uir",
                             "-M",
                             "release_fast",
                             "-m",
                             "lib,lib/lib.gh",
                             "main.gh"};
        clap::parser    p{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(p.parse())};
        const auto&     analyze{UNWRAP(cmd->as_opt<cmd::analyze_cmd>())};
        const auto&     opts{analyze.get_opts()};
        CHECK(analyze.is_test());
        CHECK(UNWRAP(opts.emit_gir_path) == "a.gir");
        CHECK(UNWRAP(opts.emit_uir_path) == "a.uir");
        CHECK(opts.mode == sema::optimize_mode::RELEASE_FAST);
        REQUIRE(opts.modules.size() == 1);
        CHECK(opts.modules[0].name == "lib");
    }

    SECTION("Code generation and linking flags are rejected") {
        const auto         flag{GENERATE(as<std::string_view>{},
                                         "-o",
                                         "--emit-llvm-ir",
                                         "--emit-llvm-bc",
                                         "--emit-asm",
                                         "--object",
                                         "-l")};
        const mock_argv    args{"ghoti", "analyze", "main.gh", flag, "x"};
        std::ostringstream error_ss;
        clap::parser       parser{args.argc(), args.argv(), error_ss, false};
        CHECK_FALSE(parser.parse());
    }
}

TEST_CASE("lsp rejects negative debounce and file-cap values") {
    const auto      flag{GENERATE(as<std::string_view>{}, "--debounce-ms", "--workspace-file-cap")};
    const mock_argv args{"ghoti", "lsp", flag, "-1"};
    std::ostringstream error_ss;
    clap::parser       parser{args.argc(), args.argv(), error_ss, false};
    CHECK_FALSE(parser.parse());
}

TEST_CASE("lsp takes the analysis flags as defaults, refusing a bad mode or module") {
    const mock_argv    good{"ghoti",
                            "lsp",
                            "--target",
                            "x86_64-linux-gnu",
                            "--cpu",
                            "native",
                            "-M",
                            "release_fast",
                            "-m",
                            "lib,lib.gh",
                            "-W",
                            "all=error",
                            "-W",
                            "unused,unused-mut=ignore"};
    std::ostringstream error_ss;
    clap::parser       accepted{good.argc(), good.argv(), error_ss, false};
    CHECK(accepted.parse());

    const mock_argv bad_mode{"ghoti", "lsp", "-M", "fastest"};
    clap::parser    refused_mode{bad_mode.argc(), bad_mode.argv(), error_ss, false};
    CHECK_FALSE(refused_mode.parse());
    const mock_argv bad_warning{"ghoti", "lsp", "-W", "unusd=error"};
    clap::parser    refused_warning{bad_warning.argc(), bad_warning.argv(), error_ss, false};
    CHECK(UNWRAP_ERR(refused_warning.parse()) == clap::error::INVALID_WARNING);
    const mock_argv bad_level{"ghoti", "lsp", "-W", "unused=loud"};
    clap::parser    refused_level{bad_level.argc(), bad_level.argv(), error_ss, false};
    CHECK(UNWRAP_ERR(refused_level.parse()) == clap::error::INVALID_WARNING);
    const mock_argv bad_module{"ghoti", "lsp", "-m", "nocomma"};
    clap::parser    refused_module{bad_module.argc(), bad_module.argv(), error_ss, false};
    CHECK(UNWRAP_ERR(refused_module.parse()) == clap::error::INVALID_MODULE_SPEC);
}

TEST_CASE("fmt with a missing path fails instead of falling back to stdin") {
    const mock_argv    args{"ghoti", "fmt", "definitely_missing_file_4242.gh"};
    std::ostringstream error_ss;
    clap::parser       parser{args.argc(), args.argv(), error_ss, false};
    CHECK(UNWRAP_ERR(parser.parse()) == clap::error::FILE_NOT_FOUND);
    CHECK_FALSE(error_ss.view().empty());
}

TEST_CASE("fmt takes --verbose") {
    const auto verbose_for{[](std::vector<std::string> extra) {
        std::vector<std::string> argv{"ghoti", "fmt"};
        argv.insert(argv.end(), extra.begin(), extra.end());
        const mock_argv args{argv};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        return UNWRAP(cmd->as_opt<cmd::formatter>()).get_opts().verbose;
    }};
    CHECK_FALSE(verbose_for({}));
    CHECK(verbose_for({"--verbose"}));
    CHECK(verbose_for({"-v"}));
}

} // namespace ghoti::tests
