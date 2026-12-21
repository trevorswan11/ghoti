#include "compiler/codegen/windows_tls.hh"
#include "compiler/target/options.hh"

#include <algorithm>
#include <filesystem>
#include <string_view>
#include <vector>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/target.hh"

namespace ghoti::codegen {

namespace {

// Defines in `module` the TLS directory with `linkage`. A weak copy gives way to a C runtime's
auto define_tls_directory(llvm::Module& module, llvm::GlobalValue::LinkageTypes linkage) -> void {
    auto&      context{module.getContext()};
    auto*      i32_ty{llvm::Type::getInt32Ty(context)};
    auto*      ptr_ty{llvm::PointerType::getUnqual(context)};
    const auto define{[&](std::string_view name,
                          llvm::Type*      type,
                          llvm::Constant*  init,
                          bool             constant,
                          std::string_view section) {
        auto* g{
            new llvm::GlobalVariable(module, type, constant, linkage, init, llvm::StringRef{name})};
        if (!section.empty()) { g->setSection(llvm::StringRef{section}); }
        return g;
    }};

    // The loader writes this thread-local slot's index, which each access reads
    auto* index{define("_tls_index", i32_ty, llvm::ConstantInt::get(i32_ty, 0), false, "")};
    // Zero-size labels bound the template, so a copy the runtime's replaces moves no thread-local
    auto* bound_ty{llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 0)};
    auto* start{
        define("_tls_start", bound_ty, llvm::ConstantAggregateZero::get(bound_ty), false, ".tls")};
    auto* end{define(
        "_tls_end", bound_ty, llvm::ConstantAggregateZero::get(bound_ty), false, ".tls$ZZZ")};
    start->setAlignment(llvm::Align{1});
    end->setAlignment(llvm::Align{1});

    // IMAGE_TLS_DIRECTORY: the template's bounds, the index's address, no callbacks
    auto* dir_ty{llvm::StructType::get(context, {ptr_ty, ptr_ty, ptr_ty, ptr_ty, i32_ty, i32_ty})};
    auto* directory{define("_tls_used",
                           dir_ty,
                           llvm::ConstantStruct::get(dir_ty,
                                                     {start,
                                                      end,
                                                      index,
                                                      llvm::ConstantPointerNull::get(ptr_ty),
                                                      llvm::ConstantInt::get(i32_ty, 0),
                                                      llvm::ConstantInt::get(i32_ty, 0)}),
                           true,
                           ".rdata$T")};
    llvm::appendToUsed(module, {index, start, end, directory});
}

} // namespace

auto add_windows_tls_directory(llvm::Module& module) -> void {
    const llvm::Triple triple{module.getTargetTriple()};
    if (!triple.isOSWindows() || module.getNamedValue("_tls_used")) { return; }
    const bool has_tls{std::ranges::any_of(
        module.globals(), [](const auto& g) { return g.isThreadLocal() && !g.isDeclaration(); })};
    if (has_tls) { define_tls_directory(module, llvm::GlobalValue::WeakAnyLinkage); }
}

auto write_windows_tls_archive(const target::target_options& target_opts,
                               const std::filesystem::path&  dir)
    -> stdx::result<std::filesystem::path, diagnostic> {
    const auto        machine{TRY(create_target_machine(target_opts))};
    llvm::LLVMContext context;
    llvm::Module      module{"ghoti_tls", context};
    configure_module_for_target(module, *machine);
    define_tls_directory(module, llvm::GlobalValue::ExternalLinkage);
    // 32-bit x86 reads the thread's TLS slots through `__tls_array`, which a C runtime defines
    if (machine->getTargetTriple().getArch() == llvm::Triple::x86) {
        module.appendModuleInlineAsm(llvm::StringRef{".globl __tls_array\n.set __tls_array, 0x2C"});
    }

    const auto object{dir / "ghoti_tls.o"};
    TRY(emit_object_file(module, *machine, object));
    const auto                               archive{dir / "libghoti_tls.a"};
    const std::vector<std::filesystem::path> members{object};
    TRY(create_static_library(archive, members, target_opts));
    return archive;
}

} // namespace ghoti::codegen
