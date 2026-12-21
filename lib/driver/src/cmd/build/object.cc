#include "driver/cmd/build/object.hh"

#include <filesystem>
#include <utility>
#include <vector>

#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "support/env.hh"
#include "support/tempfile.hh"

namespace ghoti::cmd {

auto build_obj::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();

    // A one-shot command exits without tearing the analysis down
    exit_kept<build::compilation> kept{opts_, error_stream_};
    auto&                         compilation{*kept};
    if (opts_.input_path.empty()) {
        return compilation.build_without_source(codegen::output_type::OBJECT);
    }
    auto [module, gir_mod]{TRY(compilation.analyze())};
    auto& backend{compilation.get_backend()};
    TRY(opts_.emit_debug_artifacts(
        backend, gir_mod, error_stream_, codegen::build_artifact::OBJECT));

    const auto others{TRY(compilation.link_inputs())};
    if (others.empty()) {
        auto emit_res{
            backend.emit_object(gir_mod, opts_.target_opts, opts_.opt_opts, opts_.output_path)};
        if (!emit_res) { return build::report_codegen_error(error_stream_, emit_res.error()); }
        return {};
    }

    // The program's own object is merged with the others into the one asked for
    auto own{opts_.output_path};
    own.replace_extension(".own.tmp.o");
    const tempfile own_object{std::in_place, own};
    auto           emit_res{backend.emit_object(gir_mod, opts_.target_opts, opts_.opt_opts, own)};
    if (!emit_res) { return build::report_codegen_error(error_stream_, emit_res.error()); }
    std::vector<std::filesystem::path> objects{own};
    objects.insert(objects.end(), others.begin(), others.end());
    auto merged{codegen::link_relocatable(objects, opts_.output_path, opts_.target_opts)};
    if (!merged) { return build::report_codegen_error(error_stream_, merged.error()); }
    return {};
}

} // namespace ghoti::cmd
