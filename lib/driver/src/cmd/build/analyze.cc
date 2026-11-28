#include "driver/cmd/build/analyze.hh"

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/sema/analyzer.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"

namespace ghoti::cmd {

auto analyze_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // Checking a program covers every declaration, as the LSP does
    opts_.check_all = true;
    build::compilation compilation{opts_, error_stream_};
    auto [module, gir_mod]{TRY(compilation.analyze(as_test_))};
    auto& analyzer{compilation.get_analyzer()};

    const auto artifact{as_test_ ? sema::build_artifact::TEST_EXECUTABLE
                                 : sema::build_artifact::OBJECT};
    return opts_.emit_debug_artifacts(analyzer, gir_mod, error_stream_, artifact);
}

} // namespace ghoti::cmd
