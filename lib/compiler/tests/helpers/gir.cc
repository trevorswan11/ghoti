#include "helpers/gir.hh"

#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/gir/dumper.hh"
#include "compiler/gir/module.hh"
#include "helpers/sema.hh"
#include "helpers/uir_diff.hh"

namespace ghoti::tests::helpers {

auto program_gir(helpers::sema_test_context& ctx) -> gir::module_t& {
    const auto& sema_ctx{ctx.analyzer.get_ctx()};
    ctx.program.emplace(run_uir_sema_files(*ctx.loader,
                                           ctx.root_path,
                                           {.target_opts    = sema_ctx.target_opts,
                                            .runtime_safety = sema_ctx.runtime_safety,
                                            .testing        = true,
                                            .build_mode     = sema_ctx.build_mode},
                                           ctx.libraries));
    auto& out{*(*ctx.program)->out};
    if (out.stopped_at) { FAIL("UIR Sema stopped at " << out.stopped_at->what); }
    REQUIRE(out.succeeded());
    return *out.gir;
}

auto dump_named_fn(helpers::sema_test_context& ctx, std::string_view name) -> std::string {
    for (const auto fn : program_gir(ctx).get_functions()) {
        if (fn->get_name() != name) { continue; }
        std::ostringstream ss;
        gir::dumper{ss}.dump(*fn);
        return std::string{ss.view()};
    }
    FAIL("function not found in GIR module");
    return {};
}

} // namespace ghoti::tests::helpers
