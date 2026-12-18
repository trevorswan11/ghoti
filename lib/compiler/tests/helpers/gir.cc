#include "helpers/gir.hh"

#include <algorithm>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/gir/dumper.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/segment.hh"
#include "helpers/analysis.hh"
#include "helpers/sema.hh"

namespace ghoti::tests::helpers {

auto program_gir(helpers::sema_test_context& ctx) -> gir::module_t& {
    const auto& sema_ctx{ctx.sema_ctx};
    ctx.program.emplace(analyze_files(*ctx.loader,
                                      ctx.root_path,
                                      {.target_opts    = sema_ctx.target_opts,
                                       .runtime_safety = sema_ctx.runtime_safety,
                                       .testing        = true,
                                       .build_mode     = sema_ctx.build_mode},
                                      ctx.libraries));
    auto& out{*(*ctx.program)->out};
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

auto function_named(gir::module_t& mod, std::string_view name) -> gir::function& {
    for (const auto fn : mod.get_functions()) {
        if (fn->get_name() == name) { return *fn; }
    }
    FAIL("no function '" << name << "'");
    std::unreachable();
}

auto first_of(gir::function& fn, gir::instruction_kind kind) -> gir::instruction& {
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind == kind) { return *inst; }
        }
    }
    FAIL("no " << gir::instruction_kind_name(kind) << " in '" << fn.get_name() << "'");
    std::unreachable();
}

} // namespace ghoti::tests::helpers
