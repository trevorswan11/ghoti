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

namespace {

auto erase(gir::function& fn, const gir::instruction& inst) -> void {
    for (const auto seg : fn.get_segments()) {
        std::erase_if(seg->get_instructions(), [&](const auto at) { return at.get() == &inst; });
    }
}

[[nodiscard]] auto defining(gir::function& fn, gir::local_id id) -> gir::instruction& {
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind != gir::instruction_kind::STORE && inst->result == id) { return *inst; }
        }
    }
    FAIL("nothing defines the local");
    std::unreachable();
}

} // namespace

auto place_call_by_hand(gir::function& fn) -> void {
    auto&             call{first_of(fn, gir::instruction_kind::CALL)};
    gir::instruction* store{nullptr};
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            if (inst->kind == gir::instruction_kind::STORE && inst->operands[0].is_local() &&
                inst->operands[0].local() == *call.result) {
                store = inst.get();
            }
        }
    }
    REQUIRE(store != nullptr);
    auto& slot{defining(fn, store->result ? *store->result : store->operands[1].local())};
    REQUIRE(slot.kind == gir::instruction_kind::ALLOCA);

    // The slot moves ahead of the call, where its definition dominates the use
    erase(fn, slot);
    auto& entry{fn.get_segments().front()->get_instructions()};
    entry.insert(entry.begin(), &slot);
    call.destination = gir::value{*slot.result, *slot.type};
    call.result      = stdx::none;
    erase(fn, *store);
}

auto place_result_by_hand(gir::function& fn) -> void {
    auto& ret{first_of(fn, gir::instruction_kind::RET)};
    auto& load{defining(fn, ret.operands[0].local())};
    REQUIRE(load.kind == gir::instruction_kind::LOAD);
    const auto literal{load.operands[0].local()};
    auto&      slot{defining(fn, literal)};
    const auto result{fn.make_result_slot()};
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) {
            for (auto& operand : inst->operands) {
                if (operand.is_local() && operand.local() == literal) { operand.data = result; }
            }
            if (inst->kind == gir::instruction_kind::STORE && inst->result == literal) {
                inst->result = result;
            }
        }
    }
    erase(fn, load);
    erase(fn, slot);
    ret.operands = {};
}

} // namespace ghoti::tests::helpers
