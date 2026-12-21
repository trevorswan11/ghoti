#include "compiler/codegen/llvm_optimizer.hh"
#include "compiler/target/options.hh"

#include <algorithm>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PassTimingInfo.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Pass.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/IPO/Internalize.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/opt_level.hh"

namespace ghoti::codegen {

namespace {

[[nodiscard]] constexpr auto to_llvm_opt_level(target::opt_level level) noexcept
    -> llvm::OptimizationLevel {
    switch (level) {
    case target::opt_level::O0: return llvm::OptimizationLevel::O0;
    case target::opt_level::O1: return llvm::OptimizationLevel::O1;
    case target::opt_level::O2: return llvm::OptimizationLevel::O2;
    case target::opt_level::O3: return llvm::OptimizationLevel::O3;
    case target::opt_level::Os: return llvm::OptimizationLevel::O2;
    case target::opt_level::Oz: return llvm::OptimizationLevel::O2;
    }
    return llvm::OptimizationLevel::O0;
}

// What clang does for -Os/-Oz: `optsize`, plus `minsize` for -Oz, on every definition
auto mark_size_optimized(llvm::Module& module, target::opt_level level) -> void {
    if (level != target::opt_level::Os && level != target::opt_level::Oz) { return; }
    for (auto& fn : module) {
        // `minsize` and `optnone` are incompatible, and optnone already means no optimizing
        if (fn.isDeclaration() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone)) { continue; }
        fn.addFnAttr(llvm::Attribute::OptimizeForSize);
        if (level == target::opt_level::Oz) { fn.addFnAttr(llvm::Attribute::MinSize); }
    }
}

[[nodiscard]] auto verify_mod(llvm::Module& module, std::string_view phase)
    -> stdx::result<void, diagnostic> {
    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    if (llvm::verifyModule(module, &os)) {
        return make_codegen_err(
            fmt::format("{}-optimization module verification failed: {}", phase, err_str),
            error::VERIFICATION_FAILED);
    }
    return {};
}

} // namespace

auto llvm_optimizer::optimize(llvm::Module& module, const optimizer_options& options)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();

    // Set up analysis managers
    llvm::LoopAnalysisManager     lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager    cgam;
    llvm::ModuleAnalysisManager   mam;

    // Set up instrumentations and callbacks if requested
    stdx::option<llvm::PassInstrumentationCallbacks> pic;
    stdx::option<llvm::StandardInstrumentations>     si;
    stdx::option<llvm::TimePassesHandler>            time_passes;

    if (options.debug_logging || options.time_passes) {
        pic.emplace();
        llvm::PrintPassOptions print_pass_opts;
        print_pass_opts.Verbose = options.debug_logging;
        si.emplace(context_, options.debug_logging, options.verify_each, print_pass_opts);
        si->registerCallbacks(*pic, &mam);

        if (options.time_passes) {
            time_passes.emplace(true);
            time_passes->registerCallbacks(*pic);
        }
    }

    // Set up pass builder
    llvm::PipelineTuningOptions pto;
    llvm::PassBuilder           pb{
        options.target_machine,
        pto,
        stdx::none,
        pic.transform([](auto& p) { return &p; }).value_or(nullptr),
    };

    // Freestanding: the optimizer may only introduce the memory routines compiler_rt provides,
    // never `strlen`, libm, ...
    llvm::TargetLibraryInfoImpl tlii{module.getTargetTriple()};
    tlii.disableAllFunctions();
    tlii.setAvailable(llvm::LibFunc_memcpy);
    tlii.setAvailable(llvm::LibFunc_memset);
    tlii.setAvailable(llvm::LibFunc_memmove);
    tlii.setAvailable(llvm::LibFunc_memcmp);
    tlii.setAvailable(llvm::LibFunc_bcmp);
    fam.registerPass([&tlii] { return llvm::TargetLibraryAnalysis{tlii}; });

    // Register all the basic analyses with the managers
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    mark_size_optimized(module, options.level);
    const auto              llvm_level{to_llvm_opt_level(options.level)};
    llvm::ModulePassManager mpm;

    {
        PROFILE_SCOPE("Strip everything the entry point / exports can't reach");
        if (options.internalize) {
            mpm.addPass(llvm::InternalizePass(
                [preserved = options.preserved_symbols](const llvm::GlobalValue& gv) {
                    return std::ranges::find(preserved, gv.getName().str()) != preserved.end();
                }));
            mpm.addPass(llvm::GlobalDCEPass());
        }

        // The pre-link half leaves inlining across inputs and the late passes to the linker
        const auto phase{options.lto ? llvm::ThinOrFullLTOPhase::FullLTOPreLink
                                     : llvm::ThinOrFullLTOPhase::None};
        if (options.level == target::opt_level::O0) {
            mpm.addPass(pb.buildO0DefaultPipeline(llvm_level, phase));
        } else if (options.lto) {
            mpm.addPass(pb.buildLTOPreLinkDefaultPipeline(llvm_level));
        } else {
            mpm.addPass(pb.buildPerModuleDefaultPipeline(llvm_level));
        }
    }

    {
        PROFILE_SCOPE("Run LLVM Optimizations");
        mpm.run(module, mam);
    }

    if (options.time_passes && time_passes) { time_passes->print(); }

    // Clear analysis caches
    mam.clear();
    cgam.clear();
    fam.clear();
    lam.clear();

    if (options.verify_each) { TRY(verify_mod(module, "Post")); }
    return {};
}

} // namespace ghoti::codegen
