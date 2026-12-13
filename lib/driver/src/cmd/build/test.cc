#include "driver/cmd/build/test.hh"

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/backend.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/env.hh"

namespace ghoti::cmd {

auto test_cmd::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // Without an explicit `-o`, always build to a fresh temp path that is cleaned post-run
    if (!opts_.output_explicit) { opts_.use_temp_executable_output("ghoti_test"); }

    // A one-shot command exits without tearing the analysis down
    exit_kept<build::compilation> kept{opts_, error_stream_};
    auto&                         compilation{*kept};
    auto [module, gir_mod]{TRY(compilation.analyze(true))};
    auto& backend{compilation.get_backend()};

    TRY(opts_.emit_debug_artifacts(
        backend, gir_mod, error_stream_, codegen::build_artifact::TEST_EXECUTABLE));

    auto emit_res{backend.emit_test_executable(gir_mod,
                                               opts_.target_opts,
                                               opts_.opt_opts,
                                               opts_.output_path,
                                               compilation.linker_options())};
    if (!emit_res) { return build::report_codegen_error(error_stream_, emit_res.error()); }
    return build::run_built_executable(opts_, error_stream_, !opts_.output_explicit);
}

} // namespace ghoti::cmd
