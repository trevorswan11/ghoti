#include "compiler/codegen/foreign_input.hh"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/llvm_optimizer.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "compiler/runtime/compiler_rt.hh"

namespace ghoti::codegen {

namespace {

// The backend names a module's assembly this way in what it reports
constexpr std::string_view MODULE_ASM_NAME{"<inline asm>"};

[[nodiscard]] auto read_file(const std::filesystem::path& path)
    -> stdx::result<std::string, diagnostic> {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return make_codegen_err(fmt::format("could not read '{}'", path.generic_string()),
                                error::MODULE_LOAD_ERROR);
    }
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// A file's assembly is the whole of an otherwise empty module, which the backend's own assembler
// reads for the target as it would an `asm` block
[[nodiscard]] auto assemble(const std::filesystem::path& input_path,
                            llvm::TargetMachine&         target_machine,
                            const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic> {
    const auto        text{TRY(read_file(input_path))};
    llvm::LLVMContext context;
    llvm::Module      mod{input_path.generic_string(), context};
    configure_module_for_target(mod, target_machine);
    mod.setModuleInlineAsm(text);

    auto emitted{emit_object_file(mod, target_machine, output_path, false)};
    if (emitted) { return {}; }
    auto message{emitted.error().get_message().value_or("the assembler failed")};
    if (const auto at{message.find(MODULE_ASM_NAME)}; at != std::string::npos) {
        message.replace(at, MODULE_ASM_NAME.size(), input_path.generic_string());
    }
    return make_codegen_err(std::move(message), error::OBJECT_EMISSION_FAILED);
}

[[nodiscard]] auto compile_ir(const std::filesystem::path& input_path,
                              llvm::TargetMachine&         target_machine,
                              const optimizer_options&     opt_options,
                              const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic> {
    llvm::LLVMContext  context;
    llvm::SMDiagnostic problem;
    auto               mod{llvm::parseIRFile(input_path.string(), problem, context)};
    if (!mod) {
        const auto where{problem.getLineNo() > 0 ? fmt::format("{}:{}:{}",
                                                               input_path.generic_string(),
                                                               problem.getLineNo(),
                                                               problem.getColumnNo() + 1)
                                                 : input_path.generic_string()};
        return make_codegen_err(fmt::format("{}: {}", where, problem.getMessage().str()),
                                error::MODULE_LOAD_ERROR);
    }

    // IR written for another architecture would be laid out and called the wrong way
    const auto& target{target_machine.getTargetTriple()};
    const auto& written{mod->getTargetTriple()};
    if (!written.empty() && written.getArch() != target.getArch()) {
        return make_codegen_err(fmt::format("'{}' is LLVM IR for '{}', but the build is for '{}'",
                                            input_path.generic_string(),
                                            written.str(),
                                            target.str()),
                                error::UNSUPPORTED_TARGET);
    }
    configure_module_for_target(*mod, target_machine);

    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    if (llvm::verifyModule(*mod, &os)) {
        return make_codegen_err(
            fmt::format("'{}' is not valid LLVM IR: {}", input_path.generic_string(), err_str),
            error::VERIFICATION_FAILED);
    }

    if (opt_options.level != opt_level::O0) {
        optimizer_options opts{opt_options};
        opts.target_machine = &target_machine;
        llvm_optimizer optimizer{context};
        TRY(optimizer.optimize(*mod, opts));
    }
    return emit_object_file(*mod, target_machine, output_path, false);
}

} // namespace

auto input_kind_of(const std::filesystem::path& path) -> input_kind {
    const auto ext{path.extension().string()};
    // Only the capital tells preprocessed assembly from plain
    if (ext == ".S") { return input_kind::PREPROCESSED_ASSEMBLY; }
    auto lower{ext};
    stdx::string::inplace_lower(lower);
    if (lower == ".o" || lower == ".obj") { return input_kind::OBJECT; }
    if (lower == ".a" || lower == ".lib") { return input_kind::ARCHIVE; }
    if (lower == ".s") { return input_kind::ASSEMBLY; }
    if (lower == ".ll" || lower == ".bc") { return input_kind::LLVM_IR; }
    return input_kind::GHOTI;
}

auto add_input_compiler_rt(extra_linker_options&                  linker_opts,
                           const target_options&                  target_opts,
                           gsl::span<const std::filesystem::path> objects)
    -> stdx::result<void, diagnostic> {
    if (!linker_opts.compiler_rt) { return {}; }
    for (const auto& object : objects) {
        if (linker_opts.builtins) { return {}; }
        if (input_kind_of(object) != input_kind::OBJECT) { continue; }
        auto archive{runtime::resolve_compiler_rt(target_opts, object, *linker_opts.compiler_rt)};
        if (!archive) {
            if (archive.error().get_error() == error::OBJECT_READ_FAILED) { continue; }
            return stdx::err{archive.error()};
        }
        linker_opts.builtins = *archive;
    }
    return {};
}

auto compile_foreign_input(const std::filesystem::path& input_path,
                           const target_options&        target_opts,
                           const optimizer_options&     opt_options,
                           const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    auto target_machine{TRY(create_target_machine(target_opts))};
    switch (input_kind_of(input_path)) {
    case input_kind::ASSEMBLY: return assemble(input_path, *target_machine, output_path);
    case input_kind::LLVM_IR:
        return compile_ir(input_path, *target_machine, opt_options, output_path);
    case input_kind::PREPROCESSED_ASSEMBLY:
        return make_codegen_err(
            fmt::format("'{}' needs a C preprocessor, which ghoti doesn't have; preprocess it "
                        "and pass the '.s' file",
                        input_path.generic_string()),
            error::MODULE_LOAD_ERROR);
    default:
        return make_codegen_err(
            fmt::format("'{}' is not assembly or LLVM IR", input_path.generic_string()),
            error::MODULE_LOAD_ERROR);
    }
}

auto link_objects(gsl::span<const std::filesystem::path> objects,
                  const std::filesystem::path&           output_path,
                  output_type                            type,
                  const target_options&                  target_opts,
                  const extra_linker_options& linker_opts) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    if (objects.empty()) {
        return make_codegen_err("there is nothing to link", error::LINKING_FAILED);
    }
    if (type == output_type::STATIC_LIBRARY) {
        return create_static_library(output_path, objects, target_opts);
    }

    auto effective{linker_opts};
    TRY(add_input_compiler_rt(effective, target_opts, objects));
    std::vector<std::filesystem::path> rest{objects.begin() + 1, objects.end()};
    effective.objects = rest;
    if (type == output_type::DYNAMIC_LIBRARY) {
        return link_dynamic_library(objects.front(), output_path, target_opts, effective);
    }
    return link_executable(objects.front(), output_path, target_opts, effective);
}

} // namespace ghoti::codegen
