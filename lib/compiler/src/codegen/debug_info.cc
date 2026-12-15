#include "compiler/codegen/debug_info.hh"

#include <filesystem>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Metadata.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>

#include "ghoti/config.h"

namespace ghoti::codegen {

namespace {

// The DWARF version a target's debuggers read: Apple's lldb and tools still default to 4
[[nodiscard]] auto dwarf_version_for(const llvm::Triple& triple) -> u32 {
    return triple.isOSDarwin() ? 4 : 5;
}

} // namespace

debug_info::debug_info(llvm::Module& mod, std::string_view root_file, bool optimized)
    : module_{mod}, builder_{mod}, optimized_{optimized} {
    const llvm::Triple triple{mod.getTargetTriple()};
    if (triple.isWindowsMSVCEnvironment()) {
        mod.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    } else {
        mod.addModuleFlag(llvm::Module::Warning, "Dwarf Version", dwarf_version_for(triple));
    }
    mod.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);

    // C, which debuggers print structs and pointers of best, until they know ghoti
    unit_         = builder_.createCompileUnit(llvm::DISourceLanguageName{llvm::dwarf::DW_LANG_C99},
                                               &file_of(root_file),
                                               fmt::format("ghoti {}", GHOTI_VERSION_STR),
                                               optimized,
                                               "",
                                               0);
    unknown_type_ = builder_.createSubroutineType(builder_.getOrCreateTypeArray({}));
}

auto debug_info::file_of(std::string_view path) -> llvm::DIFile& {
    if (const auto found{files_.find(std::string{path})}; found != files_.end()) {
        return *found->second;
    }
    const std::filesystem::path written{path};
    auto* file{builder_.createFile(written.filename().string(), written.parent_path().string())};
    files_.emplace(std::string{path}, file);
    return *file;
}

auto debug_info::define_function(llvm::Function& fn, const gir::function& from)
    -> llvm::DISubprogram& {
    auto& file{from.get_source_file().empty() ? *unit_->getFile()
                                              : file_of(from.get_source_file())};

    auto flags{llvm::DISubprogram::SPFlagDefinition};
    if (optimized_) { flags |= llvm::DISubprogram::SPFlagOptimized; }
    if (fn.hasLocalLinkage()) { flags |= llvm::DISubprogram::SPFlagLocalToUnit; }

    // The linkage name only when it isn't the name written, as C's would be
    const auto name{from.get_source_name()};
    const auto linkage{fn.getName() == llvm::StringRef{name.data(), name.size()} ? llvm::StringRef{}
                                                                                 : fn.getName()};
    auto*      subprogram{builder_.createFunction(&file,
                                                  llvm::StringRef{name.data(), name.size()},
                                                  linkage,
                                                  &file,
                                                  from.get_line(),
                                                  unknown_type_,
                                                  from.get_line(),
                                                  llvm::DINode::FlagPrototyped,
                                                  flags)};
    fn.setSubprogram(subprogram);
    return *subprogram;
}

auto debug_info::location(llvm::DISubprogram& scope, stdx::option<source_location> at)
    -> llvm::DILocation* {
    if (!at) { return llvm::DILocation::get(module_.getContext(), 0, 0, &scope); }
    const auto shown{at->one_based()};
    return llvm::DILocation::get(
        module_.getContext(), static_cast<u32>(shown.line), static_cast<u32>(shown.column), &scope);
}

auto debug_info::declaration(llvm::DISubprogram& scope) -> llvm::DILocation* {
    return llvm::DILocation::get(module_.getContext(), scope.getLine(), 0, &scope);
}

auto debug_info::finalize() -> void { builder_.finalize(); }

} // namespace ghoti::codegen
