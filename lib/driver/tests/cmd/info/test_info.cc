#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/info/env.hh"
#include "driver/cmd/info/targets.hh"
#include "driver/cmd/lsp/json.hh"
#include "ghoti/config.h"
#include "support/subprocess.hh"
#include "support/test.hh"
#include "target/triple.hh"

namespace ghoti::tests {

TEST_CASE("targets lists the host, the linked architectures and common triples") {
    std::ostringstream out;
    std::ostringstream err;
    cmd::targets_cmd   cmd{{}, err, out};
    REQUIRE(cmd.execute());

    const auto text{out.view()};
    CHECK(text.contains(fmt::format("Host target: {}", target::host_triple())));
    CHECK(text.contains("  x86_64 "));
    CHECK(text.contains("  aarch64 "));
    CHECK(text.contains("  x86_64-unknown-linux-gnu\n"));
    CHECK(text.contains("  wasm32-unknown-unknown\n"));
    CHECK(text.contains("Operating systems:\n  linux, macos, "));
    CHECK(text.contains("ABIs:\n  gnu, gnueabi, "));
    // No backend is built for these, so neither the architecture nor a triple is offered
    CHECK_FALSE(text.contains("mips"));
    CHECK_FALSE(text.contains("sparc"));
    CHECK(err.view().empty());
}

TEST_CASE("targets lists a target's CPUs and features") {
    std::ostringstream out;
    std::ostringstream err;

    SECTION("CPU models") {
        cmd::targets_cmd cmd{{.target = "x86_64-unknown-linux-gnu", .cpus = true}, err, out};
        REQUIRE(cmd.execute());
        const auto text{out.view()};
        CHECK(text.contains("CPUs for x86_64-unknown-linux-gnu"));
        CHECK(text.contains("  generic\n  native\n"));
        CHECK(text.contains("  skylake\n"));
        CHECK_FALSE(text.contains("CPU features for"));
    }

    SECTION("Features come with LLVM's summary") {
        cmd::targets_cmd cmd{{.target = "aarch64-unknown-linux-gnu", .features = true}, err, out};
        REQUIRE(cmd.execute());
        const auto text{out.view()};
        CHECK(text.contains("CPU features for aarch64-unknown-linux-gnu"));
        CHECK(text.contains("  neon "));
        CHECK_FALSE(text.contains("  skylake"));
    }

    SECTION("A target with no backend is refused") {
        cmd::targets_cmd cmd{{.target = "mips-unknown-linux-gnu", .cpus = true}, err, out};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::INVALID_TARGET);
        CHECK(err.view().contains("no 'mips' backend"));
        CHECK(out.view().empty());
    }
}

TEST_CASE("targets and env print JSON for a program to read") {
    std::ostringstream out;
    std::ostringstream err;

    SECTION("The target list") {
        cmd::targets_cmd cmd{{.json = true}, err, out};
        REQUIRE(cmd.execute());
        const auto parsed = UNWRAP(lsp::json::parse(out.view()));
        CHECK(parsed.value("host", "") == target::host_triple());
        CHECK(parsed.member("architectures").size() > 4);
        CHECK(parsed.member("architectures")[usize{0}].contains("description"));
        CHECK(parsed.member("operating_systems").dump().contains("\"linux\""));
        CHECK(parsed.member("abis").dump().contains("\"musl\""));
        CHECK(parsed.member("common_targets").dump().contains("\"x86_64-unknown-linux-gnu\""));
        CHECK(out.view().ends_with("}\n"));
    }

    SECTION("A target's CPUs and features") {
        cmd::targets_cmd cmd{
            {.target = "x86_64-unknown-linux-gnu", .cpus = true, .features = true, .json = true},
            err,
            out};
        REQUIRE(cmd.execute());
        const auto parsed = UNWRAP(lsp::json::parse(out.view()));
        CHECK(parsed.value("target", "") == "x86_64-unknown-linux-gnu");
        CHECK(parsed.member("cpus").dump().starts_with("[\"generic\",\"native\","));
        CHECK(parsed.member("cpus").dump().contains("\"skylake\""));
        CHECK(parsed.member("features").dump().contains("{\"description\":"));
    }

    SECTION("The environment, whole or by name") {
        cmd::env_cmd all{{}, err, out, true};
        REQUIRE(all.execute());
        const auto parsed = UNWRAP(lsp::json::parse(out.view()));
        CHECK(parsed.value("version", "") == GHOTI_VERSION_STR);
        CHECK(parsed.value("host", "") == target::host_triple());
        CHECK(parsed.contains("cache_dir"));
        CHECK(parsed.value("local_cache_dir", "").ends_with(".ghoti-cache"));

        std::ostringstream one;
        cmd::env_cmd       named{{"host"}, err, one, true};
        REQUIRE(named.execute());
        CHECK(one.view() == fmt::format("{{\"host\":\"{}\"}}\n", target::host_triple()));

        std::ostringstream none;
        cmd::env_cmd       wrong{{"nonsense"}, err, none, true};
        CHECK(UNWRAP_ERR(wrong.execute()) == clap::error::UNKNOWN_ENV_NAME);
        CHECK(none.view().empty());
    }
}

TEST_CASE("env prints the compiler's configuration") {
    std::ostringstream out;
    std::ostringstream err;

    SECTION("Every entry as name=value") {
        cmd::env_cmd cmd{{}, err, out};
        REQUIRE(cmd.execute());
        const auto text{out.view()};
        CHECK(text.starts_with(fmt::format("version={}\n", GHOTI_VERSION_STR)));
        CHECK(text.contains(fmt::format("llvm_version={}\n", codegen::llvm_version())));
        CHECK(text.contains(fmt::format("host={}\n", target::host_triple())));
        CHECK(text.contains("std="));
        CHECK(text.contains("std.gh\n"));
        CHECK(text.contains("compiler_rt="));
    }

    SECTION("Named entries print bare values in the order asked") {
        cmd::env_cmd cmd{{"host", "version"}, err, out};
        REQUIRE(cmd.execute());
        CHECK(out.view() == fmt::format("{}\n{}\n", target::host_triple(), GHOTI_VERSION_STR));
    }

    SECTION("An unknown name is an error") {
        cmd::env_cmd cmd{{"nonsense"}, err, out};
        CHECK(UNWRAP_ERR(cmd.execute()) == clap::error::UNKNOWN_ENV_NAME);
        CHECK(err.view().contains("'nonsense'"));
    }
}

TEST_CASE("targets and env subcommand parsers") {
    SECTION("targets with flags") {
        const mock_argv args{
            "ghoti", "targets", "--target", "aarch64-unknown-linux-gnu", "--cpus", "--json"};
        clap::parser parser{args.argc(), args.argv(), std::cerr, false};
        auto         cmd{UNWRAP(parser.parse())};
        const auto&  opts{UNWRAP(cmd->as_opt<cmd::targets_cmd>()).get_opts()};
        CHECK(UNWRAP(opts.target) == "aarch64-unknown-linux-gnu");
        CHECK(opts.cpus);
        CHECK(opts.json);
        CHECK_FALSE(opts.features);
    }

    SECTION("env with names") {
        const mock_argv args{"ghoti", "env", "std", "host"};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        const auto&     names{UNWRAP(cmd->as_opt<cmd::env_cmd>()).get_names()};
        CHECK(names == std::vector<std::string>{"std", "host"});
    }
}

TEST_CASE("A build refuses a target no backend handles before compiling") {
    std::ostringstream err;

    SECTION("Unknown architecture") {
        const mock_argv args{"ghoti", "build-obj", "main.gh", "--target", "bogus-unknown-linux"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_TARGET);
        CHECK(err.view().contains("unknown architecture 'bogus' in target 'bogus-unknown-linux'"));
        CHECK(err.view().contains("'ghoti targets'"));
    }

    SECTION("Architecture without a backend") {
        const mock_argv args{"ghoti", "build-obj", "main.gh", "--target", "mips-unknown-linux-gnu"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_TARGET);
        CHECK(err.view().contains("no 'mips' backend"));
    }

    SECTION("An operating system nothing knows, with the name it is closest to") {
        const mock_argv args{"ghoti", "build-obj", "main.gh", "--target", "x86_64-unknown-linx"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_TARGET);
        CHECK(err.view().contains("unknown operating system 'linx'"));
        CHECK(err.view().contains("did you mean 'linux'?"));
    }

    SECTION("The language server refuses one too") {
        const mock_argv args{"ghoti", "lsp", "--target", "x86_64-unknown-linx"};
        clap::parser    parser{args.argc(), args.argv(), err, false};
        CHECK(UNWRAP_ERR(parser.parse()) == clap::error::INVALID_TARGET);
    }

    SECTION("A supported target still parses") {
        const mock_argv args{
            "ghoti", "build-obj", "main.gh", "--target", "riscv64-unknown-linux-gnu"};
        clap::parser parser{args.argc(), args.argv(), err, false};
        auto         cmd{UNWRAP(parser.parse())};
        CHECK(cmd->is<cmd::build_obj>());
    }
}

} // namespace ghoti::tests
