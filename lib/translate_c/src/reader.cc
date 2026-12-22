#include "translate_c/reader.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <clang/AST/ASTConsumer.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TokenKinds.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/Utils.h>
#include <clang/Lex/MacroInfo.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <fmt/format.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "lower.hh"
#include "nodes.hh"
#include "system_includes.hh"
#include "translate_c/model.hh"

namespace ghoti::translate_c {

namespace {

// The 0-based line of the declaration that follows the header in the file that probes it
constexpr usize SENTINEL_LINE{1};

// Keeps what clang reports, each with the place it names, less what it says of the probes
class collector final : public clang::DiagnosticConsumer {
  public:
    collector(std::vector<read_diagnostic>& out, std::string probes, read_diagnostic end) noexcept
        : out_{out}, probes_{std::move(probes)}, header_end_{std::move(end)} {}

    // Whether clang found an error in what the caller wrote, so nothing can be translated
    [[nodiscard]] auto failed() const noexcept -> bool { return failed_; }
    // Whether clang took issue with the probe on a 0-based line: an error, or anything at all
    [[nodiscard]] auto probe_failed(usize line, bool any) const -> bool {
        return probe_errors_.contains(line) || (any && probe_warnings_.contains(line));
    }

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

        // What the header left unfinished is only found past its end, where the sentinel is
        if (!probes_.empty() && diagnostic.path == probes_ && diagnostic.line <= SENTINEL_LINE) {
            diagnostic.path   = header_end_.path;
            diagnostic.line   = header_end_.line;
            diagnostic.column = header_end_.column;
        }

        // A probe clang can't make sense of only says its macro isn't a constant or a type
        const bool probing{!probes_.empty() && diagnostic.path == probes_};
        in_probe_ = level == Note ? in_probe_ : probing;
        if (probing && diagnostic.level == severity::ERROR) {
            probe_errors_.emplace(diagnostic.line);
        } else if (probing && diagnostic.level == severity::WARNING) {
            probe_warnings_.emplace(diagnostic.line);
        }
        if (in_probe_) { return; }
        failed_ |= diagnostic.level == severity::ERROR;
        out_.emplace_back(std::move(diagnostic));
    }

  private:
    std::vector<read_diagnostic>& out_;
    std::string                   probes_;
    // Where the header's text ends, which an error past it is reported at
    read_diagnostic header_end_;
    bool            failed_{false};
    // Whether the last diagnostic that wasn't a note was a probe's, whose notes go with it
    bool                                in_probe_{false};
    ankerl::unordered_dense::set<usize> probe_errors_;
    ankerl::unordered_dense::set<usize> probe_warnings_;
};

// Notes each macro the header leaves defined, in the order they were
class collecting_macros final : public clang::PreprocessOnlyAction {
  public:
    explicit collecting_macros(std::vector<macro>& out) noexcept : out_{out} {}

  protected:
    auto EndSourceFileAction() -> void override {
        auto& preprocessor{getCompilerInstance().getPreprocessor()};
        auto& sources{preprocessor.getSourceManager()};
        struct defined {
            node<clang::IdentifierInfo> name;
            node<clang::MacroInfo>      info;
        };
        std::vector<defined> found;
        for (const auto& entry : preprocessor.macros()) {
            const auto info{maybe(preprocessor.getMacroInfo(entry.first))};
            // The compiler's own, the command line's, and one that expands to nothing are skipped
            if (!info || info->isBuiltinMacro() || info->getNumTokens() == 0) { continue; }
            const auto at{info->getDefinitionLoc()};
            if (at.isInvalid() || sources.isWrittenInBuiltinFile(at) ||
                sources.isWrittenInCommandLineFile(at)) {
                continue;
            }
            found.emplace_back(entry.first, info.get());
        }
        std::ranges::sort(found, [&](const defined& lhs, const defined& rhs) {
            return sources.isBeforeInTranslationUnit(lhs.info->getDefinitionLoc(),
                                                     rhs.info->getDefinitionLoc());
        });

        for (const auto& [name, info] : found) {
            const auto at{sources.getPresumedLoc(info->getDefinitionLoc())};
            macro      read{
                .name = name->getName().str(),
                .from = at.isValid() ? origin{at.getFilename(), at.getLine()} : origin{},
                .in_system_header = sources.isInSystemHeader(info->getDefinitionLoc()),
            };
            if (info->isFunctionLike()) {
                read.unreadable.emplace("it is a function-like macro");
            } else if (!is_expression_shaped(info->tokens())) {
                read.unreadable.emplace("its expansion is not a constant or a type");
            } else if (info->getNumTokens() == 1 &&
                       info->tokens().front().is(clang::tok::identifier)) {
                read.names.emplace(info->tokens().front().getIdentifierInfo()->getName().str());
            }
            out_.emplace_back(std::move(read));
        }
    }

  private:
    // Whether the tokens could be one expression or type, so a probe of them ends where it should
    [[nodiscard]] static auto is_expression_shaped(llvm::ArrayRef<clang::Token> tokens) -> bool {
        i64 parens{0};
        i64 brackets{0};
        for (const auto& token : tokens) {
            switch (token.getKind()) {
            case clang::tok::l_brace:
            case clang::tok::r_brace:
            case clang::tok::semi:
            case clang::tok::hash:
            case clang::tok::hashhash: return false;
            case clang::tok::l_paren:  ++parens; break;
            case clang::tok::r_paren:  --parens; break;
            case clang::tok::l_square: ++brackets; break;
            case clang::tok::r_square: --brackets; break;
            default:                   break;
            }
            if (parens < 0 || brackets < 0) { return false; }
        }
        return parens == 0 && brackets == 0;
    }

  private:
    std::vector<macro>& out_;
};

// Lowers the translation unit once clang has read all of it without an error
class translating final : public clang::ASTFrontendAction {
  public:
    translating(module_t&            out,
                const lower_options& options,
                std::vector<macro>&  macros,
                const collector&     reported) noexcept
        : out_{out}, options_{options}, macros_{macros}, reported_{reported} {}

  protected:
    auto CreateASTConsumer(clang::CompilerInstance&, llvm::StringRef)
        -> std::unique_ptr<clang::ASTConsumer> override {
        class consumer final : public clang::ASTConsumer {
          public:
            explicit consumer(translating& action) noexcept : action_{action} {}

            auto HandleTranslationUnit(clang::ASTContext& context) -> void override {
                if (action_.reported_.failed()) { return; }
                // A probe clang read with a complaint isn't what its macro means
                for (auto& probed : action_.macros_) {
                    probed.value_failed = action_.reported_.probe_failed(probed.value_line, false);
                    probed.type_failed  = action_.reported_.probe_failed(probed.type_line, true);
                }
                action_.out_ = lower(context, action_.options_, action_.macros_);
            }

          private:
            translating& action_;
        };
        return std::make_unique<consumer>(*this);
    }

  private:
    module_t&            out_;
    const lower_options& options_;
    std::vector<macro>&  macros_;
    const collector&     reported_;
};

// An object clang's frontend writes in place of only reading its input
struct emitted {
    std::string     object;
    compile_options how;
};

// The arguments clang's frontend takes to read `input` as `options` asks, or to compile it
[[nodiscard]] auto frontend_arguments(const read_options&          options,
                                      const llvm::Triple&          triple,
                                      const system_headers&        system,
                                      const std::string&           input,
                                      const stdx::option<emitted>& emit = stdx::none) {
    std::vector<std::string> args{
        "-triple", triple.str(), "-x", "c", "-std=" + options.standard, "-ferror-limit", "0"};
    if (emit) {
        // Sections of their own let the link drop what the program never reaches
        if (emit->how.bitcode) {
            args.insert(args.end(), {"-emit-llvm-bc", "-flto=full", "-flto-unit"});
        } else {
            args.emplace_back("-emit-obj");
        }
        // The same format ghoti's own code is described in, so one debugger reads both
        if (emit->how.debug_info) {
            args.emplace_back("-debug-info-kind=constructor");
            if (triple.isWindowsMSVCEnvironment()) {
                args.emplace_back("-gcodeview");
            } else {
                args.emplace_back(triple.isOSDarwin() ? "-dwarf-version=4" : "-dwarf-version=5");
            }
        }
        args.insert(args.end(),
                    {"-O" + emit->how.level,
                     "-ffunction-sections",
                     "-fdata-sections",
                     "-mrelocation-model",
                     "pic",
                     "-o",
                     emit->object});
    } else {
        args.emplace_back("-fsyntax-only");
        // A C header documents with plain comments as often as with `/**` ones
        if (options.lowering.documentation) { args.emplace_back("-fparse-all-comments"); }
    }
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
    args.emplace_back(input);
    return args;
}

// Where the text of the header at `path` ends, past any line breaks that close it
[[nodiscard]] auto end_of(const std::string& path) -> read_diagnostic {
    read_diagnostic end{.level = severity::ERROR, .message = {}, .path = path};
    std::ifstream   in{path, std::ios::binary};
    std::string     line;
    for (usize at{0}; std::getline(in, line); ++at) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        if (line.empty()) { continue; }
        end.line   = at;
        end.column = line.size();
    }
    return end;
}

// Keeps every file the preprocessor reads, a system header's as much as the project's
class every_file final : public clang::DependencyCollector {
  public:
    auto needSystemDependencies() -> bool override { return true; }
};

// Runs `action` with `probes` standing in for `probes_path`, answering with the files read
[[nodiscard]] auto run(clang::FrontendAction&          action,
                       const std::vector<std::string>& args,
                       collector&                      consumer,
                       const std::string&              probes_path,
                       const std::string& probes) -> stdx::option<std::vector<std::string>> {
    std::vector<const char*> argv;
    argv.reserve(args.size());
    for (const auto& arg : args) { argv.emplace_back(arg.c_str()); }

    clang::DiagnosticOptions argument_options;
    clang::DiagnosticsEngine argument_diagnostics{
        clang::DiagnosticIDs::create(), argument_options, &consumer, false};
    auto invocation{std::make_shared<clang::CompilerInvocation>()};
    if (!clang::CompilerInvocation::CreateFromArgs(*invocation, argv, argument_diagnostics)) {
        return stdx::none;
    }

    // Each diagnostic is reported by the caller, which needs no count after them
    invocation->getDiagnosticOpts().ShowCarets = false;
    if (!probes_path.empty()) {
        invocation->getPreprocessorOpts().addRemappedFile(
            probes_path, llvm::MemoryBuffer::getMemBufferCopy(probes, probes_path).release());
    }
    clang::CompilerInstance compiler{std::move(invocation)};
    compiler.createVirtualFileSystem(llvm::vfs::getRealFileSystem(), &consumer);
    compiler.createDiagnostics(&consumer, false);
    const auto files{std::make_shared<every_file>()};
    compiler.addDependencyCollector(files);
    // Clang counts a probe it couldn't read as an error, which the consumer knows to leave out
    DISCARD(compiler.ExecuteAction(action));

    std::vector<std::string> read;
    for (const auto& file : files->getDependencies()) {
        if (file != probes_path) { read.emplace_back(file); }
    }
    return read;
}

} // namespace

auto find_header(const std::filesystem::path& written,
                 const std::filesystem::path& from,
                 const read_options&          options) -> stdx::option<std::filesystem::path> {
    const auto found{
        [](const std::filesystem::path& candidate) -> stdx::option<std::filesystem::path> {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(candidate, ec)) { return stdx::none; }
            return std::filesystem::absolute(candidate, ec).lexically_normal();
        }};
    if (written.is_absolute()) { return found(written); }

    // The order clang searches for a quoted include in
    if (auto beside{found(from / written)}) { return beside; }
    for (const auto& dir : options.include_dirs) {
        if (auto named{found(std::filesystem::path{dir} / written)}) { return named; }
    }
    for (const auto& dir : options.system_include_dirs) {
        if (auto named{found(std::filesystem::path{dir} / written)}) { return named; }
    }
    if (options.builtin_include_dir) {
        if (auto own{found(*options.builtin_include_dir / written)}) { return own; }
    }
    if (!options.host_system_includes) { return stdx::none; }

    const llvm::Triple triple{llvm::Triple::normalize(
        options.triple.empty() ? llvm::sys::getDefaultTargetTriple() : options.triple)};
    for (const auto& dir : host_system_includes(triple).dirs) {
        if (auto named{found(std::filesystem::path{dir} / written)}) { return named; }
    }
    return stdx::none;
}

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

    // What the header leaves defined is only known once it is preprocessed, so that is done first
    std::error_code    ec;
    const auto         header{std::filesystem::absolute(options.header, ec).generic_string()};
    std::vector<macro> macros;
    std::vector<read_diagnostic> preprocessing;
    {
        collector         ignored{preprocessing, {}, {}};
        collecting_macros action{macros};
        DISCARD(run(action, frontend_arguments(options, triple, system, header), ignored, {}, {}));
    }

    // Clang folds each macro as an initializer and as a type, in a file that includes the header
    const auto  probes_path{header + ".ghoti-translate-c.c"};
    std::string probes{fmt::format("#include \"{}\"\nenum {{ __ghoti_end_of_header }};\n", header)};
    usize       line{SENTINEL_LINE + 1};
    for (usize i{0}; i < macros.size(); ++i) {
        if (macros[i].unreadable) { continue; }
        macros[i].value_line = line++;
        macros[i].type_line  = line++;
        probes += fmt::format("__auto_type {} = ({});\ntypedef {} {};\n",
                              value_probe_name(i),
                              macros[i].name,
                              macros[i].name,
                              type_probe_name(i));
    }

    collector   consumer{result.diagnostics, probes_path, end_of(header)};
    translating action{result.translated, options.lowering, macros, consumer};
    auto        read{run(action,
                         frontend_arguments(options, triple, system, probes_path),
                         consumer,
                         probes_path,
                         probes)};
    result.failed = !read || consumer.failed();
    if (read) { result.included = std::move(*read); }
    return result;
}

auto compile(const read_options&          options,
             const std::filesystem::path& object,
             const compile_options&       how) -> read_result {
    read_result        result;
    const llvm::Triple triple{llvm::Triple::normalize(
        options.triple.empty() ? llvm::sys::getDefaultTargetTriple() : options.triple)};
    system_headers     system;
    if (options.host_system_includes) { system = host_system_includes(triple); }
    result.searched = system.dirs;

    std::error_code      ec;
    const auto           source{std::filesystem::absolute(options.header, ec).generic_string()};
    collector            consumer{result.diagnostics, {}, {}};
    const emitted        emit{object.string(), how};
    const auto           arguments{frontend_arguments(options, triple, system, source, emit)};
    clang::EmitObjAction to_object;
    clang::EmitBCAction  to_bitcode;
    auto                 read{how.bitcode ? run(to_bitcode, arguments, consumer, {}, {})
                                          : run(to_object, arguments, consumer, {}, {})};
    result.failed = !read || consumer.failed() || !std::filesystem::is_regular_file(object, ec);
    if (read) { result.included = std::move(*read); }
    return result;
}

} // namespace ghoti::translate_c
