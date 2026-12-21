#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/target/options.hh"
#include "driver/cmd/build/executable.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Every example with a main builds with debug info, unoptimized and optimized") {
    codegen::llvm_scope scope;
    const auto          level{GENERATE(target::opt_level::O0, target::opt_level::O2)};
    CAPTURE(level);

    // Each module is verified as it is built, the debug info with it
    const auto examples{UNWRAP(mod::find_stdlib()).parent_path().parent_path().parent_path() /
                        "examples"};
    std::vector<std::filesystem::path> programs;
    for (const auto& entry : std::filesystem::directory_iterator{examples}) {
        if (entry.path().extension() != ".gh") { continue; }
        if (path_utils::read_file(entry.path()).contains("pub const main")) {
            programs.emplace_back(entry.path());
        }
    }
    REQUIRE_FALSE(programs.empty());

    const tempdir dir{"debug_info_examples"};
    for (const auto& program : programs) {
        CAPTURE(program.filename().string());
        std::ostringstream said;
        cmd::build_exe build{{.input_path  = program,
                              .output_path = dir.path / program.filename().replace_extension(
                                                            codegen::get_default_output_extension(
                                                                codegen::output_type::EXECUTABLE)),
                              .target_opts = {.level = level},
                              .opt_opts    = {.level = level, .debug_info = true},
                              .debug_info  = true},
                             said};
        const auto     built{build.execute()};
        INFO(said.str());
        CHECK(built);
    }
}

} // namespace ghoti::tests
