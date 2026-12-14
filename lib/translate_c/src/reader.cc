#include "translate_c/reader.hh"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <clang/AST/ASTConsumer.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/FrontendAction.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include "lower.hh"
#include "system_includes.hh"

namespace ghoti::translate_c {

namespace {

// Keeps what clang reports, each with the place in the header it names
class collector final : public clang::DiagnosticConsumer {
  public:
    explicit collector(std::vector<read_diagnostic>& out) noexcept : out_{out} {}

    auto HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& info)
        -> void override {
        clang::DiagnosticConsumer::HandleDiagnostic(level, info);
        using enum clang::DiagnosticsEngine::Level;
        if (level == Ignored || level == Remark) { return; }

        llvm::SmallString<256> message;
        info.FormatDiagnostic(message);
        read_diagnostic diagnostic{
            .level   = level == Note      ? severity::NOTE
                       : level == Warning ? severity::WARNING
                                          : severity::ERROR,
            .message = std::string{message},
        };
        if (info.hasSourceManager() && info.getLocation().isValid()) {
            const auto at{info.getSourceManager().getPresumedLoc(info.getLocation())};
            if (at.isValid()) {
                diagnostic.path   = at.getFilename();
                diagnostic.line   = at.getLine() - 1;
                diagnostic.column = at.getColumn() - 1;
            }
        }
        out_.emplace_back(std::move(diagnostic));
    }

  private:
    std::vector<read_diagnostic>& out_;
};

// Lowers the translation unit once clang has read all of it without an error
class translating final : public clang::ASTFrontendAction {
  public:
    translating(module_t& out, const lower_options& options) noexcept
        : out_{out}, options_{options} {}

  protected:
    auto CreateASTConsumer(clang::CompilerInstance&, llvm::StringRef)
        -> std::unique_ptr<clang::ASTConsumer> override {
        class consumer final : public clang::ASTConsumer {
          public:
            consumer(module_t& out, const lower_options& options) noexcept
                : out_{out}, options_{options} {}

            auto HandleTranslationUnit(clang::ASTContext& context) -> void override {
                if (context.getDiagnostics().hasErrorOccurred()) { return; }
                out_ = lower(context, options_);
            }

          private:
            module_t&            out_;
            const lower_options& options_;
        };
        return std::make_unique<consumer>(out_, options_);
    }

  private:
    module_t&            out_;
    const lower_options& options_;
};

// The arguments clang's frontend takes to read the header as `options` asks
[[nodiscard]] auto frontend_arguments(const read_options&   options,
                                      const llvm::Triple&   triple,
                                      const system_headers& system) {
    std::vector<std::string> args{
        "-triple", triple.str(), "-x", "c", "-std=" + options.standard, "-fsyntax-only"};
    // Visual Studio's headers are written for Microsoft's compiler, whatever the environment
    if (system.microsoft || triple.isWindowsMSVCEnvironment()) {
        args.insert(args.end(),
                    {"-fms-extensions", "-fms-compatibility", "-fms-compatibility-version=19.33"});
    } else {
        args.emplace_back("-fgnuc-version=4.2.1");
        if (triple.isOSWindows()) { args.emplace_back("-fdeclspec"); }
    }

    for (const auto& dir : options.include_dirs) { args.insert(args.end(), {"-I", dir}); }
    for (const auto& dir : options.system_include_dirs) {
        args.insert(args.end(), {"-isystem", dir});
    }
    if (options.builtin_include_dir) {
        args.insert(args.end(), {"-internal-isystem", options.builtin_include_dir->string()});
    }
    for (const auto& dir : system.dirs) {
        args.insert(args.end(), {"-internal-externc-isystem", dir});
    }
    for (const auto& name : options.defines) { args.insert(args.end(), {"-D", name}); }
    for (const auto& name : options.undefines) { args.insert(args.end(), {"-U", name}); }
    for (const auto& file : options.forced_includes) {
        args.insert(args.end(), {"-include", file});
    }
    args.insert(args.end(), options.extra_args.begin(), options.extra_args.end());
    args.emplace_back(options.header.string());
    return args;
}

} // namespace

auto read(const read_options& options) -> read_result {
    read_result        result;
    const llvm::Triple triple{llvm::Triple::normalize(
        options.triple.empty() ? llvm::sys::getDefaultTargetTriple() : options.triple)};
    system_headers     system;
    if (options.host_system_includes) { system = host_system_includes(triple); }
    result.searched = system.dirs;
    result.searched.insert(result.searched.begin(),
                           options.system_include_dirs.begin(),
                           options.system_include_dirs.end());

    const auto               args{frontend_arguments(options, triple, system)};
    std::vector<const char*> argv;
    for (const auto& arg : args) { argv.emplace_back(arg.c_str()); }

    collector                consumer{result.diagnostics};
    clang::DiagnosticOptions argument_options;
    clang::DiagnosticsEngine argument_diagnostics{
        clang::DiagnosticIDs::create(), argument_options, &consumer, false};
    auto invocation{std::make_shared<clang::CompilerInvocation>()};
    if (!clang::CompilerInvocation::CreateFromArgs(*invocation, argv, argument_diagnostics)) {
        result.failed = true;
        return result;
    }

    // Each diagnostic is reported by the caller, which needs no count after them
    invocation->getDiagnosticOpts().ShowCarets = false;
    clang::CompilerInstance compiler{std::move(invocation)};
    compiler.createVirtualFileSystem(llvm::vfs::getRealFileSystem(), &consumer);
    compiler.createDiagnostics(&consumer, false);
    translating action{result.translated, options.lowering};
    result.failed = !compiler.ExecuteAction(action) || compiler.getDiagnostics().hasErrorOccurred();
    return result;
}

} // namespace ghoti::translate_c
