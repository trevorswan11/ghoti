#include "compiler/codegen/windows_tls.hh"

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

#include "compiler/codegen/linker.hh"
#include "compiler/codegen/target.hh"

namespace ghoti::codegen {

namespace {

// Defines in `module` the TLS directory, one copy per program however many objects carry it
auto define_tls_directory(llvm::Module& module) -> void {
    auto&      context{module.getContext()};
    auto*      i8_ty{llvm::Type::getInt8Ty(context)};
    auto*      i32_ty{llvm::Type::getInt32Ty(context)};
    auto*      ptr_ty{llvm::PointerType::getUnqual(context)};
    const auto define{[&](std::string_view name,
                          llvm::Type*      type,
                          llvm::Constant*  init,
                          bool             constant,
                          std::string_view section) {
        auto* g{new llvm::GlobalVariable(module,
                                         type,
                                         constant,
                                         llvm::GlobalValue::LinkOnceODRLinkage,
                                         init,
                                         llvm::StringRef{name})};
        g->setComdat(module.getOrInsertComdat(g->getName()));
        if (!section.empty()) { g->setSection(llvm::StringRef{section}); }
        return g;
    }};

    // The loader writes this thread-local slot's index, which each access reads
    auto* index{define("_tls_index", i32_ty, llvm::ConstantInt::get(i32_ty, 0), false, "")};
    // `.tls` sorts before the `.tls$` data and `.tls$ZZZ` after it, so these bound the template
    auto* start{define("_tls_start", i8_ty, llvm::ConstantInt::get(i8_ty, 0), false, ".tls")};
    auto* end{define("_tls_end", i8_ty, llvm::ConstantInt::get(i8_ty, 0), false, ".tls$ZZZ")};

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
    if (has_tls) { define_tls_directory(module); }
}

auto write_windows_tls_archive(const target_options& target_opts, const std::filesystem::path& dir)
    -> stdx::result<std::filesystem::path, diagnostic> {
    const auto        machine{TRY(create_target_machine(target_opts))};
    llvm::LLVMContext context;
    llvm::Module      module{"ghoti_tls", context};
    configure_module_for_target(module, *machine);
    define_tls_directory(module);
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
