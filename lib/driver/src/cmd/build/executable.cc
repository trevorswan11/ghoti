#include "driver/cmd/build/executable.hh"

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/env.hh"

namespace ghoti::cmd {

auto build_exe::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // A one-shot command exits without tearing the analysis down
    exit_kept<build::compilation> kept{opts_, error_stream_};
    auto&                         compilation{*kept};
    if (opts_.input_path.empty()) {
        return compilation.build_without_source(codegen::output_type::EXECUTABLE);
    }
    compilation.get_ctx().entry_point = true;
    auto [module, gir_mod]{TRY(compilation.analyze())};
    auto& backend{compilation.get_backend()};

    TRY(opts_.emit_debug_artifacts(
        backend, gir_mod, error_stream_, codegen::build_artifact::EXECUTABLE));

    auto emit_res{backend.emit_executable(gir_mod,
                                          opts_.target_opts,
                                          opts_.opt_opts,
                                          opts_.output_path,
                                          compilation.linker_options())};
    if (!emit_res) { return build::report_codegen_error(error_stream_, emit_res.error()); }
    return {};
}

} // namespace ghoti::cmd
