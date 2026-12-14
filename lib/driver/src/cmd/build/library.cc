#include "driver/cmd/build/library.hh"

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/error.hh"
#include "compiler/codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/env.hh"

namespace ghoti::cmd {

auto build_lib::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // A one-shot command exits without tearing the analysis down
    exit_kept<build::compilation> kept{opts_, error_stream_};
    auto&                         compilation{*kept};
    if (opts_.input_path.empty()) {
        return compilation.build_without_source(opts_.dynamic
                                                    ? codegen::output_type::DYNAMIC_LIBRARY
                                                    : codegen::output_type::STATIC_LIBRARY);
    }
    auto [module, gir_mod]{TRY(compilation.analyze())};
    auto& backend{compilation.get_backend()};

    TRY(opts_.emit_debug_artifacts(
        backend, gir_mod, error_stream_, codegen::build_artifact::LIBRARY));

    stdx::result<void, codegen::diagnostic> emit_res;
    if (opts_.dynamic) {
        emit_res = backend.emit_dynamic_library(gir_mod,
                                                opts_.target_opts,
                                                opts_.opt_opts,
                                                opts_.output_path,
                                                compilation.linker_options());
    } else {
        emit_res = backend.emit_static_library(gir_mod,
                                               opts_.target_opts,
                                               opts_.opt_opts,
                                               opts_.output_path,
                                               {.objects = compilation.linker_options().objects});
    }

    if (!emit_res) { return build::report_codegen_error(error_stream_, emit_res.error()); }
    return {};
}

} // namespace ghoti::cmd
