#include "driver/cmd/build/analyze.hh"

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/backend.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/env.hh"

namespace ghoti::cmd {

auto analyze_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // Checking a program covers every declaration, as the LSP does
    opts_.check_all = true;
    // One run reports every syntax error with what the rest of the program gets wrong
    opts_.recover_syntax = true;
    // A one-shot command exits without tearing the analysis down
    exit_kept<build::compilation> kept{opts_, error_stream_};
    auto&                         compilation{*kept};
    auto [module, gir_mod]{TRY(compilation.analyze(as_test_))};
    auto& backend{compilation.get_backend()};

    const auto artifact{as_test_ ? codegen::build_artifact::TEST_EXECUTABLE
                                 : codegen::build_artifact::OBJECT};
    return opts_.emit_debug_artifacts(backend, gir_mod, error_stream_, artifact);
}

} // namespace ghoti::cmd
